// GifCam for Nintendo DSi
// Hold A: capture frames from the outer camera. Release A: the buffered
// frames are assembled into a single animated GIF and written to the SD
// card, one frame at a time so the console never appears to "freeze" during
// saving. Press SELECT to cycle the GIF framerate (3/6/12 fps). Press B to
// cancel an in-progress save (writes out what was encoded so far) or to
// clear the buffer and go back to a fresh, smooth preview.
//
// The bottom screen's color scheme is a homage to the Nintendo DSi Camera
// app's own UI: teal for "ready" (like its Camera button), coral/pink for
// recording (like the highlighted weekend cells in its calendar), and
// orange for saving (like its Album button/gallery). A real bitmap layer
// with rounded-rect panels was attempted and reverted -- the sub screen's
// only VRAM bank big enough for a full-screen 16-bit bitmap (bank C, 128KB)
// is already used by the text console; the only other bank available for
// sub backgrounds (H) is just 32KB, nowhere near enough. So this is a
// color-only homage: the whole background changes color per state, no
// rounded corners or icons.
//
// Built against BlocksDS (https://blocksds.skylyrac.net), which is the SDK
// with actual working DSi camera support. This will NOT build against
// classic devkitARM/libnds -- that toolchain has no camera driver.
//
// IMPORTANT: the camera-reading code in this file was written against
// BlocksDS's documentation, not against a byte-for-byte comparison with the
// official example (I couldn't fetch its source), so some behavior around
// cameraTransferActive()/ndmaBusy() is still not fully understood -- see the
// comments around "watchdog" below. Everything else (GIF encoding, UI, save
// state machine) has been tested on real hardware feedback from the person
// building this.

#include <nds.h>
#include <filesystem.h>
#include <fat.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>
#include "gif_encoder.h"
#include "gif_decoder.h"
#include "png_writer.h"
#include "png_reader.h"

// Preview capture resolution (fixed by the camera hardware's preview mode)
#define CAM_WIDTH  256
#define CAM_HEIGHT 192
#define FRAME_PIXELS (CAM_WIDTH * CAM_HEIGHT)
#define FRAME_BYTES  (FRAME_PIXELS * sizeof(uint16_t))

// How many frames we're willing to buffer in RAM while A is held.
#define MAX_FRAMES 60

#define LOOP_HZ 60
static const int fps_options[] = { 3, 6, 12 };
#define NUM_FPS_OPTIONS 3
// Named like actual camcorder/recording modes instead of showing raw fps
// numbers, which don't mean much on their own -- what actually matters in
// practice is the tradeoff each one makes between smoothness and how long
// you can hold A before the buffer fills up (see MAX_FRAMES above). Names
// picked to fit the retro/GB Camera feel of the rest of the app.
static const char *fps_mode_names[NUM_FPS_OPTIONS] = { "STOP-MOTION", "CLASSICA", "FLUIDA" };
static int fps_index = 2; // start at 12fps ("FLUIDA")
static int gif_fps = 12;
static int sample_every_n_loops = LOOP_HZ / 12;

// Playback speed of the exported GIF, DECOUPLED from the capture fps above.
// gif_fps/sample_every_n_loops control how many real distinct frames get
// captured (i.e. how heavy it is on the hardware and how much buffer time
// you get); this controls how fast the resulting GIF plays back once
// opened, regardless of that. Low value = fast/snappy playback (a "sped up"
// look) even if the source was captured at just 3fps. GIF delay is in units
// of 1/100s; most viewers treat anything below ~2 as "as fast as possible".
#define GIF_PLAYBACK_DELAY_CS 3 // ~33 "fps" worth of playback speed

// How often the live preview is resampled and re-filtered, in main loop
// iterations (the loop runs at the console's ~59.8Hz vblank rate). This is
// intentionally decoupled from both the GIF capture fps (SELECT) and the
// camera hardware's own, unreliable "transfer done" detection -- see the
// comment in the main loop for why. 2 = refresh every 2 loops (~30Hz),
// which is smooth without spending so much CPU time on filtering (GB Cam/
// mosaic/ASCII are real per-pixel work on a CPU with no hardware divide)
// that the rest of the app -- button reads, GIF saving -- starts lagging.
// Lower = smoother preview but more CPU spent on it; raise this if filters
// feel like they're dragging everything else down on real hardware.
#define PREVIEW_REFRESH_INTERVAL 2

static void apply_fps_setting(void)
{
    gif_fps = fps_options[fps_index];
    sample_every_n_loops = LOOP_HZ / gif_fps;
}

#define CAMERA_NDMA_CHANNEL 3

// How long A must be held (in loop iterations, ~60/s) before it counts as
// "recording a GIF" rather than "taking a single photo". Below this, a
// press+release is a quick tap.
#define TAP_THRESHOLD_LOOPS 15 // ~250ms

// ---- Game Boy Camera-inspired filters -----------------------------------
//
// Applied when a frame is captured into the buffer (not to the live
// preview), so the on-screen viewfinder always shows the raw feed while the
// saved GIF gets the retro treatment. GB_CAM is the main event: the Game
// Boy Camera's signature look came from reducing the image to just 4 shades
// with ordered (Bayer) dithering, which is what actually gave it that
// dot-pattern, low-bit-depth character rather than a smooth grayscale
// gradient. The others (negative, mosaic, edge/sketch) echo other
// effects/shutter patterns it shipped with.

typedef enum { FILTER_NONE, FILTER_GBCAM, FILTER_GBCAM_GREEN, FILTER_NEGATIVE, FILTER_MOSAIC, FILTER_EDGE, FILTER_ASCII, FILTER_COUNT } FilterMode;
static FilterMode filter_mode = FILTER_NONE;
static const char *filter_names[FILTER_COUNT] = { "NORMALE", "GB CAM", "GB VERDE", "NEGATIVO", "MOSAICO", "CONTORNI", "ASCII" };

// ---- GIF loop format ------------------------------------------------------
//
// Combines the two things requested into one cycle-able setting: whether
// the saved GIF repeats forever or stops after 5 total plays, and whether
// it plays straight through (classic) or forward-then-backward (ping-pong).
typedef enum { LOOP_CLASSIC_INFINITE, LOOP_CLASSIC_5X, LOOP_PINGPONG_INFINITE, LOOP_PINGPONG_5X, LOOP_MODE_COUNT } LoopMode;
static LoopMode loop_mode = LOOP_CLASSIC_INFINITE;
static const char *loop_mode_names[LOOP_MODE_COUNT] = {
    "CLASSICO INF", "CLASSICO x5", "PINGPONG INF", "PINGPONG x5"
};

static inline int loop_is_pingpong(void)
{
    return loop_mode == LOOP_PINGPONG_INFINITE || loop_mode == LOOP_PINGPONG_5X;
}

// ---- Camera selection (outer/rear vs inner/front-facing) -----------------
//
// The DSi has two cameras, same as its own Camera app: the outer one on the
// back (for photographing whatever's in front of you) and the inner one
// above the screen (for selfies). Y switches between them.
static bool camera_is_inner = false;
static const char *camera_names[2] = { "ESTERNA", "INTERNA (selfie)" };

static void apply_camera_selection(void)
{
    cameraSelect(camera_is_inner ? CAMERA_INNER : CAMERA_OUTER);
}

// Declared here (rather than further down, closer to where they're
// populated) because total_frames_to_encode()/source_frame_index() below
// need them, and both of those are needed by start_saving()/saving_step()
// later in the file. C requires the declaration before first use.
static uint16_t *frames[MAX_FRAMES];
static int frame_count = 0;

// Value written into the GIF's NETSCAPE2.0 loop extension. Per the de-facto
// standard (Netscape's original extension, followed by essentially all
// modern viewers): this is the number of repeats AFTER the first play, not
// the total play count -- so "5 total plays" means writing 4 here. Some
// viewers are known to be off-by-one on this (see README), which is a
// long-standing GIF format quirk, not something fixable from the encoder
// side.
static inline int loop_netscape_value(void)
{
    if (loop_mode == LOOP_CLASSIC_5X || loop_mode == LOOP_PINGPONG_5X)
        return 4;
    return 0; // infinite
}

// How many frames actually get encoded once ping-pong duplication (if
// selected) is taken into account, and which *source* frame a given
// encoding step corresponds to. Ping-pong plays forward through all
// captured frames, then backward excluding both endpoints (already shown
// once each), so it loops seamlessly: 1,2,3..N,N-1,N-2..2, back to 1, ...
static int total_frames_to_encode(void)
{
    if (loop_is_pingpong() && frame_count >= 3)
        return frame_count * 2 - 2;
    return frame_count;
}

static int source_frame_index(int step)
{
    if (loop_is_pingpong() && frame_count >= 3) {
        if (step < frame_count)
            return step;
        return frame_count - 2 - (step - frame_count);
    }
    return step;
}

// 5-bit-to-8-bit channel expansion, precomputed once instead of a division
// ("(v*255)/31") on every single pixel. The ARM9 in the DSi has no hardware
// integer divide, so a division by a non-power-of-2 constant like 31
// compiles to a slow software routine -- expensive when it runs once per
// pixel per filter pass. A 32-entry lookup avoids it entirely.
static const uint8_t LUT5_TO_8[32] = {
      0,   8,  16,  24,  32,  41,  49,  57,
     65,  74,  82,  90,  98, 106, 115, 123,
    131, 139, 148, 156, 164, 172, 180, 189,
    197, 205, 213, 222, 230, 238, 246, 255,
};

static inline void unpack15(uint16_t px, int *r, int *g, int *b)
{
    *r = LUT5_TO_8[px & 0x1F];
    *g = LUT5_TO_8[(px >> 5) & 0x1F];
    *b = LUT5_TO_8[(px >> 10) & 0x1F];
}

static inline uint16_t pack15(int r, int g, int b)
{
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    return (uint16_t)(0x8000 | ((b >> 3) << 10) | ((g >> 3) << 5) | (r >> 3));
}

// Perceptual luminance, approximated with a shift instead of a division.
// The classic weights are 0.299/0.587/0.114 (summing to 1); scaled to
// integers that sum to exactly 256 (77+151+28) and finished with ">>8"
// instead of "/100", this avoids another slow software division that would
// otherwise run on every pixel of every filter pass -- the values are
// within a fraction of a percent of the textbook weights, which doesn't
// matter for a stylistic filter.
static inline int luminance(int r, int g, int b)
{
    return (r * 77 + g * 151 + b * 28) >> 8;
}

// Classic 4x4 Bayer ordered-dither matrix (values 0..15).
static const uint8_t bayer4x4[4][4] = {
    { 0,  8,  2, 10},
    {12,  4, 14,  6},
    { 3, 11,  1,  9},
    {15,  7, 13,  5},
};

// Shared by both GB Camera filters: reduces luminance to one of 4 levels
// (0..3) using ordered dithering, which is what gives the dot-pattern
// texture rather than smooth grayscale bands.
static inline int gbcam_dither_level(int lum, int x, int y)
{
    int t = bayer4x4[y & 3][x & 3];
    int dithered = lum + (t * 16 - 128) / 2;
    int level = dithered / 64;
    if (level < 0) level = 0;
    if (level > 3) level = 3;
    return level;
}

static void filter_gbcam(uint16_t *dst, const uint16_t *src, int w, int h)
{
    for (int y = 0; y < h; y++) {
        int row = y * w; // hoisted out of the inner loop -- multiplication
                          // is cheap on ARM9, but there's no reason to redo
                          // it once per pixel when once per row will do
        for (int x = 0; x < w; x++) {
            int r, g, b;
            unpack15(src[row + x], &r, &g, &b);
            int lum = luminance(r, g, b);
            int level = gbcam_dither_level(lum, x, y);
            int gray = level * 85; // 0, 85, 170, 255 -- the 4 GB Camera shades
            dst[row + x] = pack15(gray, gray, gray);
        }
    }
}

// The iconic original DMG screen's 4 shades of green, instead of gray.
static const uint8_t dmg_palette[4][3] = {
    { 15,  56, 15}, // darkest
    { 48,  98, 48},
    {139, 172, 15},
    {155, 188, 15}, // lightest
};

static void filter_gbcam_green(uint16_t *dst, const uint16_t *src, int w, int h)
{
    for (int y = 0; y < h; y++) {
        int row = y * w;
        for (int x = 0; x < w; x++) {
            int r, g, b;
            unpack15(src[row + x], &r, &g, &b);
            int lum = luminance(r, g, b);
            int level = gbcam_dither_level(lum, x, y);
            dst[row + x] = pack15(dmg_palette[level][0], dmg_palette[level][1], dmg_palette[level][2]);
        }
    }
}

static void filter_negative(uint16_t *dst, const uint16_t *src, int w, int h)
{
    for (int i = 0; i < w * h; i++) {
        int r, g, b;
        unpack15(src[i], &r, &g, &b);
        dst[i] = pack15(255 - r, 255 - g, 255 - b);
    }
}

#define MOSAIC_BLOCK 8
static void filter_mosaic(uint16_t *dst, const uint16_t *src, int w, int h)
{
    for (int by = 0; by < h; by += MOSAIC_BLOCK) {
        for (int bx = 0; bx < w; bx += MOSAIC_BLOCK) {
            int y1 = (by + MOSAIC_BLOCK < h) ? by + MOSAIC_BLOCK : h;
            int x1 = (bx + MOSAIC_BLOCK < w) ? bx + MOSAIC_BLOCK : w;
            long rs = 0, gs = 0, bs = 0;
            for (int y = by; y < y1; y++) {
                int row = y * w;
                for (int x = bx; x < x1; x++) {
                    int r, g, b;
                    unpack15(src[row + x], &r, &g, &b);
                    rs += r; gs += g; bs += b;
                }
            }
            // CAM_WIDTH (256) and CAM_HEIGHT (192) are both exact multiples
            // of MOSAIC_BLOCK (8), so every block this loop ever produces
            // is a full 8x8 = 64 pixels -- cnt is always 64 in practice.
            // Dividing by a runtime variable is a slow software division
            // regardless of what value it happens to hold, so this takes
            // the known-safe shortcut instead; the assert-like comment
            // here is the reason it's safe, not a coincidence to rely on
            // blindly if these constants ever change.
            uint16_t avg = pack15((int)(rs >> 6), (int)(gs >> 6), (int)(bs >> 6));
            for (int y = by; y < y1; y++) {
                int row = y * w;
                for (int x = bx; x < x1; x++)
                    dst[row + x] = avg;
            }
        }
    }
}

static void filter_edge(uint16_t *dst, const uint16_t *src, int w, int h)
{
    for (int y = 0; y < h; y++) {
        int row = y * w;
        int rowd = ((y + 1 < h) ? y + 1 : y) * w;
        for (int x = 0; x < w; x++) {
            int r, g, b;
            unpack15(src[row + x], &r, &g, &b);
            int lum_c = luminance(r, g, b);

            int xr = (x + 1 < w) ? x + 1 : x;
            int r2, g2, b2;
            unpack15(src[row + xr], &r2, &g2, &b2);
            int lum_r = luminance(r2, g2, b2);
            int r3, g3, b3;
            unpack15(src[rowd + x], &r3, &g3, &b3);
            int lum_d = luminance(r3, g3, b3);

            int gx = lum_r - lum_c;
            int gy = lum_d - lum_c;
            int mag = (gx < 0 ? -gx : gx) + (gy < 0 ? -gy : gy);
            int val = (mag > 40) ? 255 : 0; // threshold picked by eye
            dst[row + x] = pack15(val, val, val);
        }
    }
}

// Minimal 5x7 bitmap font for a 10-step ASCII density ramp (" .:-=+*#%@",
// darkest/emptiest to densest/brightest), hand-drawn rather than a real
// font asset -- just needs to read as recognizable density steps at this
// resolution, not be typographically accurate.
static const uint8_t ascii_font[10][7] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x00,0x00,0x00,0x00,0x00,0x00,0x04}, // '.'
    {0x00,0x04,0x00,0x00,0x04,0x00,0x00}, // ':'
    {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}, // '-'
    {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00}, // '='
    {0x04,0x04,0x04,0x1F,0x04,0x04,0x04}, // '+'
    {0x11,0x0A,0x04,0x0A,0x11,0x00,0x00}, // '*'
    {0x0A,0x1F,0x0A,0x0A,0x1F,0x0A,0x00}, // '#'
    {0x19,0x1A,0x04,0x0B,0x13,0x00,0x00}, // '%'
    {0x0E,0x11,0x17,0x15,0x17,0x10,0x0F}, // '@'
};

// Sized for the one resolution this app ever uses (256x192 -> 32x24 blocks
// of 8x8). Computed as a first pass over `src` before touching `dst` at
// all (see the comment below), so this filter is safe to run in-place
// (dst == src) -- important now that the live preview filter runs directly
// on the camera's own buffer instead of a separate display copy.
#define ASCII_BLOCKS_X (CAM_WIDTH / 8)
#define ASCII_BLOCKS_Y (CAM_HEIGHT / 8)
static uint8_t ascii_level_cache[ASCII_BLOCKS_Y * ASCII_BLOCKS_X];
static uint16_t ascii_color_cache[ASCII_BLOCKS_Y * ASCII_BLOCKS_X];

static void filter_ascii(uint16_t *dst, const uint16_t *src, int w, int h)
{
    const int block = 8;
    int blocks_x = w / block;

    // Pass 1: read everything we need from `src` and cache it. Crucially,
    // this finishes *before* dst is touched at all -- if dst and src are
    // the same buffer, clearing it (next pass) would otherwise destroy
    // source data we haven't read yet.
    for (int by = 0; by < h; by += block) {
        for (int bx = 0; bx < w; bx += block) {
            int y1 = (by + block < h) ? by + block : h;
            int x1 = (bx + block < w) ? bx + block : w;
            long rs = 0, gs = 0, bs = 0;
            for (int y = by; y < y1; y++) {
                int row = y * w;
                for (int x = bx; x < x1; x++) {
                    int r, g, b;
                    unpack15(src[row + x], &r, &g, &b);
                    rs += r; gs += g; bs += b;
                }
            }
            // Same reasoning as filter_mosaic: CAM_WIDTH/CAM_HEIGHT are
            // exact multiples of `block`, so every block here is a full
            // 8x8 = 64 pixels, safe to shift instead of dividing.
            int ar = (int)(rs >> 6), ag = (int)(gs >> 6), ab = (int)(bs >> 6);
            int lum = luminance(ar, ag, ab);
            int level = (lum * 10) >> 8;
            if (level > 9) level = 9;
            if (level < 0) level = 0;

            int cache_idx = (by / block) * blocks_x + (bx / block);
            ascii_level_cache[cache_idx] = (uint8_t)level;
            ascii_color_cache[cache_idx] = pack15(ar, ag, ab);
        }
    }

    // Pass 2: now safe to clear and draw, even in-place.
    memset(dst, 0, (size_t)w * h * sizeof(uint16_t)); // black background
    for (int by = 0; by < h; by += block) {
        for (int bx = 0; bx < w; bx += block) {
            int cache_idx = (by / block) * blocks_x + (bx / block);
            int level = ascii_level_cache[cache_idx];
            uint16_t glyph_color = ascii_color_cache[cache_idx];

            int gx0 = bx + 1, gy0 = by + 1; // small padding inside the cell
            for (int gy = 0; gy < 7; gy++) {
                uint8_t row = ascii_font[level][gy];
                for (int gx = 0; gx < 5; gx++) {
                    if (row & (1 << (4 - gx))) {
                        int px = gx0 + gx, py = gy0 + gy;
                        if (px < w && py < h)
                            dst[py * w + px] = glyph_color;
                    }
                }
            }
        }
    }
}

// Single dispatch point, called with dst == src (in-place, on the live
// camera buffer -- see the main loop) for the live preview, and used the
// same way conceptually when a frame is captured for the GIF (there dst is
// the frames[] slot, src is the already-filtered preview, so it's a plain
// copy at that point, not a second filtering pass).
//
// Every filter here is written to tolerate dst == src:
//   - gbcam/gbcam_green/negative: purely per-pixel, no cross-pixel reads,
//     trivially safe.
//   - mosaic/edge: do read neighboring pixels, but only ever pixels not
//     yet written this pass (mosaic finishes reading a whole block before
//     writing any of it back; edge reads only the current/right/below
//     pixel while scanning top-to-bottom/left-to-right, i.e. only pixels
//     not yet overwritten).
//   - ascii: explicitly two-pass (read everything into a small cache,
//     *then* clear+draw) specifically because it needs to clear the
//     buffer before drawing, which would otherwise destroy unread source
//     data when dst == src.
// If you add a filter here, it needs the same guarantee, or it'll corrupt
// the live preview intermittently in a way that's easy to miss testing
// with separate buffers and only shows up once run in-place.
static void apply_filter(uint16_t *dst, const uint16_t *src, FilterMode mode)
{
    switch (mode) {
        case FILTER_GBCAM:       filter_gbcam(dst, src, CAM_WIDTH, CAM_HEIGHT); break;
        case FILTER_GBCAM_GREEN: filter_gbcam_green(dst, src, CAM_WIDTH, CAM_HEIGHT); break;
        case FILTER_NEGATIVE:    filter_negative(dst, src, CAM_WIDTH, CAM_HEIGHT); break;
        case FILTER_MOSAIC:      filter_mosaic(dst, src, CAM_WIDTH, CAM_HEIGHT); break;
        case FILTER_EDGE:        filter_edge(dst, src, CAM_WIDTH, CAM_HEIGHT); break;
        case FILTER_ASCII:       filter_ascii(dst, src, CAM_WIDTH, CAM_HEIGHT); break;
        case FILTER_NONE:
        default:
            if (dst != src)
                memcpy(dst, src, FRAME_BYTES);
            break;
    }
}

static bool capturing = false;

typedef enum { APP_PREVIEW, APP_SAVING, APP_ALBUM_LIST, APP_ALBUM_PLAY, APP_ALBUM_INFO, APP_ALBUM_RENAME, APP_DIAGNOSTICS } AppState;
static AppState app_state = APP_PREVIEW;

// ---- Album (viewing saved GIFs) -----------------------------------------

#define MAX_ALBUM_FILES 64
static char album_files[MAX_ALBUM_FILES][40];
static int album_count = 0;
static int album_selected = 0;
static GifReader album_reader;
static int album_frame_wait = 0;
static bool album_is_photo = false; // true = static PNG, false = animated GIF

// The visible top-screen buffer -- a single VRAM background (see main()
// for its setup). Declared here at file scope, rather than as a local in
// main(), so functions like start_playback() and take_photo() can write to
// it directly without threading it through as a parameter everywhere.
// Never written by the camera's DMA transfer -- see raw_frame below.
static uint16_t *dispBuffer = NULL;

// The camera's actual DMA target: plain main RAM, NOT a VRAM background.
// This is what makes dispBuffer flicker-free -- the camera can freely
// overwrite this buffer as often as it wants without ever touching what's
// actually on screen. Filtering (or a plain copy, for FILTER_NONE) happens
// from here into dispBuffer only when a fresh frame is confirmed to have
// arrived (see the main loop).
static uint16_t raw_frame[CAM_WIDTH * CAM_HEIGHT];

static void scan_album(void)
{
    album_count = 0;
    DIR *d = opendir("sd:/gifcam");
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && album_count < MAX_ALBUM_FILES) {
        size_t len = strlen(e->d_name);
        int is_gif = len > 4 && strcasecmp(e->d_name + len - 4, ".gif") == 0;
        int is_png = len > 4 && strcasecmp(e->d_name + len - 4, ".png") == 0;
        if (is_gif || is_png) {
            strncpy(album_files[album_count], e->d_name, sizeof(album_files[0]) - 1);
            album_files[album_count][sizeof(album_files[0]) - 1] = '\0';
            album_count++;
        }
    }
    closedir(d);
}

static GifWriter gw_active;
static int encode_index = 0;
static char save_path[64];
static uint8_t current_palette[256][3];

// ---- DSi Camera-inspired graphical UI -----------------------------------
//
// The sub screen uses TWO background layers instead of just the plain text
// console: a 16-bit bitmap layer behind (drawn with colored rounded-rect
// panels, like the reference app's Camera/Album buttons) and the normal
// tiled text console in front of it. Tile color index 0 is hardware-
// transparent for backgrounds, so wherever no character is printed, the
// colored panel underneath shows through -- this is how NDS games overlay
// HUD text on background art, and is a much closer visual match to the
// reference than flat console background colors.
//
// Not verified on real hardware in this session (I can't run a DSi here) --
// if the panels don't show, or the text isn't visible over them, the most
// likely culprit is a background priority or VRAM bank mismatch; see the
// comments at subBg's setup below for what to try.

typedef enum { THEME_IDLE, THEME_REC, THEME_SAVE } Theme;
static Theme current_theme = (Theme)-1; // force initial draw

// A real bitmap panel layer (rounded rects, like the reference app) was
// attempted here and reverted: the sub screen's only VRAM bank large enough
// for a full 256x192x16bit surface is bank C (128KB), which the text
// console already needs. The only other bank available for sub BG is H,
// and it's just 32KB -- nowhere near enough for a full-screen bitmap. So
// this stays a color-only theme: the whole background changes color per
// state (teal/coral/orange, matching the reference's Camera/calendar/Album
// color language) rather than real rounded panels.
static void set_theme_colors(Theme theme)
{
    switch (theme) {
        case THEME_REC: // coral/pink, like the calendar's weekend highlight
            BG_PALETTE_SUB[0] = RGB15(29, 12, 16);
            BG_PALETTE_SUB[15] = RGB15(31, 31, 31);
            break;
        case THEME_SAVE: // warm orange/tan, like the Album button
            BG_PALETTE_SUB[0] = RGB15(29, 19, 9);
            BG_PALETTE_SUB[15] = RGB15(0, 0, 0);
            break;
        case THEME_IDLE: // teal, like the Camera button
        default:
            BG_PALETTE_SUB[0] = RGB15(6, 20, 17);
            BG_PALETTE_SUB[15] = RGB15(31, 31, 31);
            break;
    }
}

// Redraws the static parts of the layout whenever the theme changes.
// Called on state transitions, not every frame -- the dynamic bits (bars,
// counters) are updated separately by positioning the cursor to rows 5-6,
// reserved for exactly that.
//
// Layout is the same repeated pattern used on every screen in this app
// (title, separator, STATO line, content area, separator, CONTROLLI
// section) so once you've learned to read one screen, you can read all of
// them -- that consistency is the main thing meant to make this approachable
// without having read the README first.
static void redraw_theme(Theme theme)
{
    current_theme = theme;
    set_theme_colors(theme);
    consoleClear();

    printf("           GifCam DSi\n");
    printf("================================\n\n");

    switch (theme) {
        case THEME_REC:
            printf("STATO: REGISTRAZIONE\n");
            break;
        case THEME_SAVE:
            printf("STATO: SALVATAGGIO\n");
            break;
        case THEME_IDLE:
        default:
            printf("STATO: PRONTO\n");
            break;
    }
    // Rows 5-6 are reserved for dynamic bar/message content, printed
    // separately (see saving_step(), take_photo(), the capture-bar code in
    // the main loop, etc).

    printf("\x1b[8;0H--------------------------------\n");
    printf("IMPOSTAZIONI ATTUALI\n");
    printf(" Modalita'  : %s (~%ds)\n", fps_mode_names[fps_index], MAX_FRAMES / gif_fps);
    printf(" Filtro      : %s\n", filter_names[filter_mode]);
    printf(" Loop        : %s\n", loop_mode_names[loop_mode]);
    printf(" Fotocamera  : %s\n", camera_names[camera_is_inner ? 1 : 0]);

    printf("\x1b[15;0H--------------------------------\n");
    printf("CONTROLLI\n");
    printf(" A      tocca=foto  tieni=video\n");
    printf(" B      annulla / pulisci\n");
    printf(" L / R  cambia loop / filtro\n");
    printf(" SELECT modalita    START album\n");
    printf(" Y      cambia fotocamera\n");
    printf(" L+R (insieme)  diagnostica\n");
}

// Uses the same title/separator/STATO/content/separator/CONTROLLI pattern
// as the main screen, so it reads the same way despite being a totally
// different mode -- and reuses the orange theme (like the reference app's
// Album button) for the same reason redraw_theme uses teal/coral elsewhere.
static void album_file_path(int index, char *out, size_t out_size)
{
    snprintf(out, out_size, "sd:/gifcam/%.40s", album_files[index]);
}

static void draw_album_list(void)
{
    set_theme_colors(THEME_SAVE);
    consoleClear();

    printf("           GifCam DSi\n");
    printf("================================\n\n");
    printf("STATO: ALBUM (%d file)\n\n", album_count);

    if (album_count == 0) {
        printf("  Niente salvato ancora.\n");
    } else {
        int visible = 12;
        int start = 0;
        if (album_selected >= visible)
            start = album_selected - visible + 1;
        for (int i = start; i < album_count && i < start + visible; i++)
            printf("%c%.28s\n", (i == album_selected) ? '>' : ' ', album_files[i]);
    }

    printf("\x1b[20;0H--------------------------------\n");
    printf("CONTROLLI\n");
    printf(" SU/GIU sfoglia  A apri  X info\n");
    printf(" B / START torna alla fotocamera\n");
}

// ---- File info + rename -------------------------------------------------

#define RENAME_MAX_LEN 31 // fits exactly in the 32-column console (see below)
static char rename_buffer[RENAME_MAX_LEN + 1];
static int rename_cursor = 0;

// A fixed character set to cycle through with UP/DOWN, rather than a real
// keyboard -- there's no touchscreen text entry anywhere else in this app,
// and adding the system's on-screen keyboard would be a much bigger, riskier
// change to make blind (no hardware here to test it on). Trailing spaces
// are trimmed on save, which is how you make a name shorter than it started.
static const char rename_charset[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-. ";
#define RENAME_CHARSET_LEN ((int)(sizeof(rename_charset) - 1))

static void draw_album_info(void)
{
    set_theme_colors(THEME_SAVE);
    consoleClear();

    printf("           GifCam DSi\n");
    printf("================================\n\n");
    printf("STATO: INFO FILE\n\n");
    printf(" %.28s\n\n", album_files[album_selected]);

    char path[64];
    album_file_path(album_selected, path, sizeof(path));
    struct stat st;
    if (stat(path, &st) == 0) {
        // KB via a shift instead of a divide -- 1024 is a power of 2, and
        // this is the same "no hardware integer divide on this CPU" reason
        // behind most of the other optimization work in this codebase.
        long size_kb = (long)st.st_size >> 10;
        printf(" Peso : %ld KB\n", size_kb);

        struct tm *t = gmtime(&st.st_mtime);
        if (t) {
            printf(" Data : %02d/%02d/%04d %02d:%02d\n",
                   t->tm_mday, t->tm_mon + 1, t->tm_year + 1900,
                   t->tm_hour, t->tm_min);
        }
    } else {
        printf(" (impossibile leggere le info)\n");
    }

    printf("\x1b[20;0H--------------------------------\n");
    printf("CONTROLLI\n");
    printf(" A rinomina    B torna alla lista\n");
}

static void draw_rename_screen(void)
{
    set_theme_colors(THEME_REC); // a distinct color while actively editing
    consoleClear();

    printf("           GifCam DSi\n");
    printf("================================\n\n");
    printf("STATO: RINOMINA\n\n");
    printf("%s\n", rename_buffer);
    // A second line with a "^" under the character being edited.
    for (int i = 0; i < rename_cursor; i++) printf(" ");
    printf("^\n");

    printf("\x1b[20;0H--------------------------------\n");
    printf("CONTROLLI\n");
    printf(" SU/GIU cambia carattere\n");
    printf(" SN/DX  sposta cursore\n");
    printf(" A salva   B annulla\n");
}

static void start_rename(void)
{
    strncpy(rename_buffer, album_files[album_selected], RENAME_MAX_LEN);
    rename_buffer[RENAME_MAX_LEN] = '\0';
    rename_cursor = 0;
    app_state = APP_ALBUM_RENAME;
    draw_rename_screen();
}

static void confirm_rename(void)
{
    // Trim trailing spaces (how a name gets shortened, see rename_charset
    // comment above) and refuse to save an empty result.
    int len = (int)strlen(rename_buffer);
    while (len > 0 && rename_buffer[len - 1] == ' ')
        len--;
    rename_buffer[len] = '\0';

    if (len == 0) {
        app_state = APP_ALBUM_INFO;
        draw_album_info();
        return;
    }

    char old_path[64], new_path[64];
    album_file_path(album_selected, old_path, sizeof(old_path));
    snprintf(new_path, sizeof(new_path), "sd:/gifcam/%.40s", rename_buffer);

    if (rename(old_path, new_path) == 0) {
        strncpy(album_files[album_selected], rename_buffer, sizeof(album_files[0]) - 1);
        album_files[album_selected][sizeof(album_files[0]) - 1] = '\0';
    }
    app_state = APP_ALBUM_INFO;
    draw_album_info();
}

static void start_playback(void)
{
    if (album_count == 0)
        return;

    const char *name = album_files[album_selected];
    size_t len = strlen(name);
    album_is_photo = (len > 4 && strcasecmp(name + len - 4, ".png") == 0);

    char path[64];
    snprintf(path, sizeof(path), "sd:/gifcam/%.40s", name);

    if (album_is_photo) {
        int rw, rh;
        if (!png_read(path, dispBuffer, CAM_WIDTH * CAM_HEIGHT, &rw, &rh)) {
            printf("\x1b[5;0HErrore: impossibile aprire la foto.");
            return;
        }
    } else {
        if (!gif_reader_open(&album_reader, path)) {
            printf("\x1b[5;0HErrore: impossibile aprire il file.");
            return;
        }
    }

    app_state = APP_ALBUM_PLAY;
    album_frame_wait = 0;
    consoleClear();

    printf("           GifCam DSi\n");
    printf("================================\n\n");
    printf("STATO: %s\n", album_is_photo ? "VISUALIZZAZIONE" : "RIPRODUZIONE");
    printf(" %.28s\n", name);

    printf("\x1b[20;0H--------------------------------\n");
    printf("CONTROLLI\n");
    printf(" B      torna alla lista\n");
    printf(" START  torna alla fotocamera\n");
}

static void stop_playback(void)
{
    if (!album_is_photo)
        gif_reader_close(&album_reader);
    app_state = APP_ALBUM_LIST;
    draw_album_list();
}

// Technical/debug info about what the camera hardware is actually doing --
// moved to its own screen (reached by holding L+R together) instead of
// being crammed into the main screen, where an ever-growing loop counter
// eventually got wide enough to wrap the console and scroll the whole
// layout apart. Static parts drawn once here; the numbers themselves are
// refreshed separately (see the main loop) using fixed-width fields so this
// can never happen again regardless of how long the app has been running.
static void draw_diagnostics_screen(void)
{
    set_theme_colors(THEME_IDLE);
    consoleClear();

    printf("           GifCam DSi\n");
    printf("================================\n\n");
    printf("STATO: DIAGNOSTICA\n\n");
    printf("Info tecniche sulla fotocamera,\n");
    printf("utili solo per il debug.\n");

    printf("\x1b[20;0H--------------------------------\n");
    printf("CONTROLLI\n");
    printf(" L+R (insieme)  torna indietro\n");
}

// ---- GIF saving state machine ------------------------------------------

static int next_capture_index(void)
{
    static int counter = 0;
    char path[64];
    struct stat st;
    do {
        counter++;
        snprintf(path, sizeof(path), "sd:/gifcam/capture_%04d.gif", counter);
    } while (stat(path, &st) == 0);
    return counter;
}

static void start_saving(void)
{
    if (frame_count == 0) {
        app_state = APP_PREVIEW;
        return;
    }

    redraw_theme(THEME_SAVE);
    printf("\x1b[5;0HCalcolo palette...");

    mkdir("sd:/gifcam", 0777);
    int idx = next_capture_index();
    snprintf(save_path, sizeof(save_path), "sd:/gifcam/capture_%04d.gif", idx);

    gif_build_adaptive_palette(frames, frame_count, CAM_WIDTH, CAM_HEIGHT, current_palette);

    if (!gif_start(&gw_active, save_path, CAM_WIDTH, CAM_HEIGHT, GIF_PLAYBACK_DELAY_CS, loop_netscape_value(), current_palette)) {
        printf("\x1b[5;0HErrore: impossibile creare il file.");
        app_state = APP_PREVIEW;
        return;
    }

    encode_index = 0;
    app_state = APP_SAVING;
}

static void saving_step(void)
{
    int total = total_frames_to_encode();
    if (encode_index < total) {
        int src = source_frame_index(encode_index);
        gif_add_frame(&gw_active, frames[src]);
        encode_index++;

        int pct = (encode_index * 100) / total;
        int bar_width = 24;
        int filled = (encode_index * bar_width) / total;
        printf("\x1b[5;0H[");
        for (int i = 0; i < bar_width; i++)
            printf(i < filled ? "#" : "-");
        printf("]\x1b[6;0H%3d%% completato          ", pct);
    } else {
        gif_close(&gw_active);
        printf("\x1b[5;0HSalvato: %d frame (cattura %dfps)  ", total, gif_fps);
        frame_count = 0;
        app_state = APP_PREVIEW;
        redraw_theme(THEME_IDLE);
    }
}

static void abort_saving(void)
{
    gif_close(&gw_active);
    frame_count = 0;
    app_state = APP_PREVIEW;
    redraw_theme(THEME_IDLE);
    printf("\x1b[5;0HAnnullato dal salvataggio.");
}

// Single-shot photo, taken on a quick tap of A (as opposed to holding it
// down to record a GIF). Saves whatever the (possibly filtered) live
// preview is currently showing -- same "what you see is what you get"
// principle as GIF capture.
static int photo_counter = 0;

static void take_photo(uint16_t *preview)
{
    mkdir("sd:/gifcam", 0777);
    char path[64];
    struct stat st;
    do {
        photo_counter++;
        snprintf(path, sizeof(path), "sd:/gifcam/photo_%04d.png", photo_counter);
    } while (stat(path, &st) == 0);

    redraw_theme(THEME_IDLE);
    printf("\x1b[5;0HSalvo foto...");
    if (png_write(path, preview, CAM_WIDTH, CAM_HEIGHT))
        printf("\x1b[5;0HFoto salvata!            ");
    else
        printf("\x1b[5;0HErrore salvataggio foto. ");
}

int main(int argc, char **argv)
{
    // --- SPLASH SCREEN --------------------------------------------------
    consoleDemoInit();
    BG_PALETTE_SUB[0] = RGB15(31, 31, 31);
    BG_PALETTE_SUB[15] = RGB15(0, 0, 0);
    printf("\n\n\n\n\n\n\n\n\n\n\n");
    printf("            GifCam DSi\n");
    for (int i = 0; i < 60; i++)
        swiWaitForVBlank();
    // --- END SPLASH SCREEN ----------------------------------------------

    apply_fps_setting();

    if (!fatInitDefault()) {
        BG_PALETTE_SUB[0] = RGB15(0, 0, 0);
        BG_PALETTE_SUB[15] = RGB15(31, 31, 31);
        consoleClear();
        printf("Errore: impossibile inizializzare la SD.\n");
        while (1) swiWaitForVBlank();
    }

    for (int i = 0; i < MAX_FRAMES; i++)
        frames[i] = (uint16_t *)malloc(FRAME_BYTES);

    videoSetMode(MODE_5_2D);
    lcdMainOnTop();

    // Single VRAM background for display -- exactly the setup from the
    // very first working version of this app. What's new: the camera's
    // NDMA transfer no longer targets this buffer at all. It targets
    // raw_frame (declared above, plain main RAM), and this VRAM buffer is
    // ONLY ever written by our own filter/copy code. That's the actual
    // fix for the flicker: previously (both in the single-buffer version
    // and, differently, in an even earlier two-VRAM-background version)
    // the buffer being displayed could also get overwritten by the camera
    // itself, so it kept reverting to a raw, unfiltered frame between our
    // (infrequent, since camera frame-completion detection here is known
    // to be unreliable -- see the watchdog logic below) filter updates.
    // With the camera writing somewhere else entirely, this buffer holds
    // nothing but what we put there, so it can never "flicker back" to
    // raw on its own. BlocksDS's own documentation confirms the camera's
    // NDMA transfer can target a plain RAM buffer (their full-resolution
    // capture example does exactly this, into a buffer they call "yuv"),
    // so this isn't a novel or unverified use of the API.
    vramSetBankA(VRAM_A_MAIN_BG);
    int bg = bgInit(3, BgType_Bmp16, BgSize_B16_256x256, 0, 0);
    dispBuffer = (uint16_t *)bgGetGfxPtr(bg);

    for (int i = 0; i < FRAME_PIXELS; i++) {
        dispBuffer[i] = 0x8000 | (31 << 10); // opaque solid blue (BGR555)
        raw_frame[i] = dispBuffer[i];
    }

    cameraInit();
    apply_camera_selection();

    for (int i = 0; i < 60; i++)
        swiWaitForVBlank();

    redraw_theme(THEME_IDLE);

    bool transfer_pending = false;
    int loop_iterations = 0;
    int transfer_active_seen = 0;
    int transfers_completed = 0;
    int pending_since = 0;
    int forced_restarts = 0;
    int hold_counter = 0;
    int preview_refresh_wait = 0;
    bool lr_combo_active = false; // debounce for the L+R diagnostics shortcut

#ifdef DEBUG_NO_CAMERA
    for (int y = 0; y < CAM_HEIGHT; y++) {
        for (int x = 0; x < CAM_WIDTH; x++) {
            uint16_t r = (x * 31) / CAM_WIDTH;
            uint16_t g = (y * 31) / CAM_HEIGHT;
            uint16_t b = 15;
            dispBuffer[y * CAM_WIDTH + x] = 0x8000 | (b << 10) | (g << 5) | r;
        }
    }
    printf("\x1b[5;0HDEBUG_NO_CAMERA: pattern di test.");
#endif

    while (1) {
        swiWaitForVBlank();
        scanKeys();
        u32 down = keysDown();
        u32 held = keysHeld();
        u32 up = keysUp();

#ifndef DEBUG_NO_CAMERA
        loop_iterations++;

        // L+R held together: toggle the diagnostics screen. Checked before
        // everything else so it works from (and back out of) any state
        // that isn't actively mid-album.
        bool lr_both_held = (held & KEY_L) && (held & KEY_R);
        if (lr_both_held && !lr_combo_active) {
            lr_combo_active = true;
            if (app_state == APP_DIAGNOSTICS) {
                app_state = APP_PREVIEW;
                redraw_theme(THEME_IDLE);
            } else if (app_state == APP_PREVIEW && !capturing) {
                app_state = APP_DIAGNOSTICS;
                draw_diagnostics_screen();
            }
        } else if (!lr_both_held) {
            lr_combo_active = false;
        }

        // START: enter/exit the album (only from a safe point -- idle
        // preview, or from inside the album itself).
        if (down & KEY_START) {
            if (app_state == APP_PREVIEW && !capturing) {
                scan_album();
                album_selected = 0;
                app_state = APP_ALBUM_LIST;
                draw_album_list();
            } else if (app_state == APP_ALBUM_LIST || app_state == APP_ALBUM_INFO) {
                app_state = APP_PREVIEW;
                redraw_theme(THEME_IDLE);
            } else if (app_state == APP_ALBUM_PLAY) {
                if (!album_is_photo)
                    gif_reader_close(&album_reader);
                app_state = APP_PREVIEW;
                redraw_theme(THEME_IDLE);
            }
            // Deliberately NOT handled while APP_ALBUM_RENAME: leaving that
            // screen should always go through B (cancel) or A (save), never
            // a shortcut that could accidentally discard an edit in progress.
        }

        if (app_state == APP_ALBUM_LIST) {
            if (album_count > 0) {
                if (down & KEY_DOWN) {
                    album_selected = (album_selected + 1) % album_count;
                    draw_album_list();
                }
                if (down & KEY_UP) {
                    album_selected = (album_selected - 1 + album_count) % album_count;
                    draw_album_list();
                }
                if (down & KEY_A) {
                    start_playback();
                }
                if (down & KEY_X) {
                    app_state = APP_ALBUM_INFO;
                    draw_album_info();
                }
            }
            if (down & KEY_B) {
                app_state = APP_PREVIEW;
                redraw_theme(THEME_IDLE);
            }
        } else if (app_state == APP_ALBUM_INFO) {
            if (down & KEY_A) {
                start_rename();
            }
            if (down & KEY_B) {
                app_state = APP_ALBUM_LIST;
                draw_album_list();
            }
        } else if (app_state == APP_ALBUM_RENAME) {
            int name_len = (int)strlen(rename_buffer);
            if ((down & KEY_RIGHT) && rename_cursor < name_len - 1) {
                rename_cursor++;
                draw_rename_screen();
            }
            if ((down & KEY_LEFT) && rename_cursor > 0) {
                rename_cursor--;
                draw_rename_screen();
            }
            if (down & KEY_UP) {
                char c = rename_buffer[rename_cursor];
                const char *p = memchr(rename_charset, c, RENAME_CHARSET_LEN);
                int idx = p ? (int)(p - rename_charset) : 0;
                idx = (idx + 1) % RENAME_CHARSET_LEN;
                rename_buffer[rename_cursor] = rename_charset[idx];
                draw_rename_screen();
            }
            if (down & KEY_DOWN) {
                char c = rename_buffer[rename_cursor];
                const char *p = memchr(rename_charset, c, RENAME_CHARSET_LEN);
                int idx = p ? (int)(p - rename_charset) : 0;
                idx = (idx - 1 + RENAME_CHARSET_LEN) % RENAME_CHARSET_LEN;
                rename_buffer[rename_cursor] = rename_charset[idx];
                draw_rename_screen();
            }
            if (down & KEY_A) {
                confirm_rename();
            }
            if (down & KEY_B) {
                app_state = APP_ALBUM_INFO;
                draw_album_info();
            }
        } else if (app_state == APP_ALBUM_PLAY) {
            if (!album_is_photo) {
                // Animated GIF: keep decoding frames on their own schedule.
                // A static photo just sits in dispBuffer as-is (decoded
                // once, in start_playback()) -- nothing to do here for it.
                if (album_frame_wait <= 0) {
                    int delay_cs;
                    gif_reader_next_frame(&album_reader, dispBuffer, &delay_cs);
                    album_frame_wait = (delay_cs * 60) / 100;
                    if (album_frame_wait < 1) album_frame_wait = 1;
                } else {
                    album_frame_wait--;
                }
            }
            if (down & KEY_B) {
                stop_playback();
            }
        } else {
        // APP_PREVIEW or APP_SAVING: normal camera preview + capture logic.

        if (cameraTransferActive())
            transfer_active_seen++;

        // --- Camera transfer management: unchanged from before. This
        // decides when to kick off a NEW cameraStartTransfer() call, which
        // is a separate concern from how often we refresh what's on
        // screen (see below) -- we still don't want to blindly restart
        // transfers on a tight timer with no idea whether the camera
        // hardware is happy with that, so this keeps relying on detected
        // completion with the watchdog as a fallback.
        if (transfer_pending && !cameraTransferActive() && !ndmaBusy(CAMERA_NDMA_CHANNEL)) {
            transfer_pending = false;
            transfers_completed++;
        }
        if (transfer_pending && (loop_iterations - pending_since) > 30) {
            transfer_pending = false;
            forced_restarts++;
        }
        if (!transfer_pending) {
            cameraStartTransfer(raw_frame, MCUREG_APT_SEQ_CMD_PREVIEW, CAMERA_NDMA_CHANNEL);
            transfer_pending = true;
            pending_since = loop_iterations;
        }

        // --- Preview refresh: DELIBERATELY independent of the transfer
        // detection above. That detection is known to be unreliable (see
        // the watchdog right above, and the README) and mostly ends up
        // driven by its ~30-loop timeout rather than a real "frame done"
        // signal -- gating the preview on it meant the screen only
        // actually updated a couple of times a second, which is the
        // choppiness this was asked to fix. Since dispBuffer is never
        // touched by the camera's DMA (only by this filter step), it's
        // safe to just resample raw_frame on its own fast, fixed timer:
        // worst case we occasionally catch it mid-write and filter a
        // slightly torn frame, which reads as a minor one-frame blend
        // rather than the "flicker to raw" problem from before (that was
        // specifically caused by the camera being able to overwrite the
        // very buffer being displayed, which is no longer possible).
        if (preview_refresh_wait > 0) {
            preview_refresh_wait--;
        } else {
            preview_refresh_wait = PREVIEW_REFRESH_INTERVAL;
            // Bypasses the ARM9 data cache the same way as before -- the
            // DMA writes to raw_frame don't go through it, so without
            // this a read here could return stale pre-DMA data.
            DC_InvalidateRange(raw_frame, FRAME_BYTES);
            apply_filter(dispBuffer, raw_frame, filter_mode);
        }

        if ((down & KEY_SELECT) && app_state == APP_PREVIEW && !capturing) {
            fps_index = (fps_index + 1) % NUM_FPS_OPTIONS;
            apply_fps_setting();
            redraw_theme(THEME_IDLE);
        }

        // Guarded with "the other combo key isn't also held" so a
        // deliberate L+R press (which opens the diagnostics screen, above)
        // doesn't also cycle the filter or loop mode as a side effect.
        if ((down & KEY_R) && !(held & KEY_L) && app_state == APP_PREVIEW && !capturing) {
            filter_mode = (FilterMode)((filter_mode + 1) % FILTER_COUNT);
            redraw_theme(THEME_IDLE);
        }

        if ((down & KEY_L) && !(held & KEY_R) && app_state == APP_PREVIEW && !capturing) {
            loop_mode = (LoopMode)((loop_mode + 1) % LOOP_MODE_COUNT);
            redraw_theme(THEME_IDLE);
        }

        if ((down & KEY_Y) && app_state == APP_PREVIEW && !capturing) {
            camera_is_inner = !camera_is_inner;
            apply_camera_selection();
            // Whatever transfer was in flight was reading from the camera
            // we just switched away from -- treat it as void and let the
            // loop below start a fresh one against the new camera right
            // away, rather than waiting up to 30 iterations for the
            // watchdog to notice.
            transfer_pending = false;
            redraw_theme(THEME_IDLE);
        }

        if (app_state == APP_PREVIEW) {
            if (down & KEY_A) {
                capturing = true;
                frame_count = 0;
                hold_counter = 0;
                redraw_theme(THEME_REC);
            }

            if (capturing && (held & KEY_A)) {
                hold_counter++;
                if (hold_counter % sample_every_n_loops == 0 && frame_count < MAX_FRAMES) {
                    // dispBuffer already has the selected filter applied
                    // (refreshed independently above), so this just grabs
                    // whatever the viewfinder is currently showing --
                    // what you see is what gets saved.
                    memcpy(frames[frame_count], dispBuffer, FRAME_BYTES);
                    frame_count++;
                }
            }

            if ((down & KEY_B) && !capturing) {
                frame_count = 0;
            }

            if (up & KEY_A) {
                capturing = false;
                if (hold_counter < TAP_THRESHOLD_LOOPS) {
                    // Quick tap: discard whatever handful of frames were
                    // sampled during this brief window and take a single
                    // photo instead of a GIF.
                    frame_count = 0;
                    take_photo(dispBuffer);
                } else if (frame_count > 0) {
                    start_saving();
                } else {
                    redraw_theme(THEME_IDLE);
                }
            }

            if (frame_count >= MAX_FRAMES && capturing) {
                capturing = false;
                start_saving();
            }

            if (capturing) {
                int bar_width = 24;
                int filled = (frame_count * bar_width) / MAX_FRAMES;
                printf("\x1b[5;0H[");
                for (int i = 0; i < bar_width; i++)
                    printf(i < filled ? "#" : "-");
                printf("]\x1b[6;0H%d/%d frame in buffer    ", frame_count, MAX_FRAMES);
            }
        } else if (app_state == APP_SAVING) {
            saving_step();
            if (down & KEY_B) {
                abort_saving();
            }
        } else {
            // APP_DIAGNOSTICS: camera preview above keeps running (so
            // nothing freezes while this is open), just show the numbers.
            // Everything is a fixed-width field, and every counter is
            // wrapped with "% 1000000" (6 digits max) -- this is exactly
            // what overflowed the console and scrolled the whole layout
            // apart before, so it's bounded defensively even though in
            // practice you'd need many hours of continuous runtime to ever
            // reach 6 digits.
            if (loop_iterations % 30 == 0) {
                printf("\x1b[5;0Hloops : %6d\n", loop_iterations % 1000000);
                printf("active: %6d\n", transfer_active_seen % 1000000);
                printf("done  : %6d\n", transfers_completed % 1000000);
                printf("riavvii forzati: %4d\n", forced_restarts % 10000);
                printf("primo pixel: %04X\n", dispBuffer[0]);
            }
        }
        } // end APP_PREVIEW/APP_SAVING branch
#endif // DEBUG_NO_CAMERA
    }

#ifndef DEBUG_NO_CAMERA
    cameraDeinit();
#endif
    return 0;
}
