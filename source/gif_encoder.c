// gif_encoder.c
// See gif_encoder.h for usage notes and the quality-over-speed rationale.

#include "gif_encoder.h"
#include <stdlib.h>
#include <string.h>

#define PALETTE_SIZE  256
#define LUT_LEVELS    16   // 4 bits per channel -> 16*16*16 = 4096 entries
#define LUT_SIZE      (LUT_LEVELS * LUT_LEVELS * LUT_LEVELS)

#define MAX_CODE_BITS 12
// Power-of-2 table size (was a prime + modulo before): lets every lookup
// use a bitmask instead of a division. The ARM9 in the DSi has no hardware
// integer divide -- every "%" or "/" by a non-power-of-2 compiles to a
// software division routine that's dozens of cycles, and this hash lookup
// runs on every single pixel while encoding a frame, so this is one of the
// hottest paths in the whole app.
#define CODE_TABLE_SZ 8192
#define CODE_TABLE_MASK (CODE_TABLE_SZ - 1)

// 5-bit-to-8-bit channel expansion, precomputed once instead of computing
// "(v * 255) / 31" (a division) every time a pixel is unpacked. Only 32
// possible inputs, so a tiny static table covers every case.
static const uint8_t LUT5_TO_8[32] = {
      0,   8,  16,  24,  32,  41,  49,  57,
     65,  74,  82,  90,  98, 106, 115, 123,
    131, 139, 148, 156, 164, 172, 180, 189,
    197, 205, 213, 222, 230, 238, 246, 255,
};

// ---- Pixel format helpers ----------------------------------------------

// Native NDS bitmap pixel format is ABGR1555 (bit15 = alpha/opaque flag,
// bits 14-10 = blue, 9-5 = green, 4-0 = red).
static inline void unpack_abgr1555(uint16_t px, uint8_t *r, uint8_t *g, uint8_t *b)
{
    *r = LUT5_TO_8[px & 0x1F];
    *g = LUT5_TO_8[(px >> 5) & 0x1F];
    *b = LUT5_TO_8[(px >> 10) & 0x1F];
}

// ---- Adaptive palette (median-cut quantization) ------------------------
//
// Overview:
//   1. Build a histogram directly from the native 5-bit-per-channel pixel
//      precision (32*32*32 = 32768 buckets -- no precision lost converting
//      to 8-bit first, and it keeps the histogram a manageable size).
//   2. Collect the populated buckets into a compact list of (color, count).
//   3. Repeatedly split the most significant bucket (by pixel count) along
//      its longest color axis, at the point that balances pixel count on
//      each side, until we have up to 256 buckets or run out of colors to
//      split further.
//   4. Each final bucket's palette entry is the count-weighted average
//      color of everything in it.

#define HIST_BUCKETS (32 * 32 * 32)

typedef struct {
    uint8_t r5, g5, b5;
    uint32_t count;
} ColorEntry;

typedef struct {
    int start, end; // [start, end) range into the shared ColorEntry array
} Bucket;

static int color_r_cmp(const void *a, const void *b)
{
    return (int)((const ColorEntry *)a)->r5 - (int)((const ColorEntry *)b)->r5;
}
static int color_g_cmp(const void *a, const void *b)
{
    return (int)((const ColorEntry *)a)->g5 - (int)((const ColorEntry *)b)->g5;
}
static int color_b_cmp(const void *a, const void *b)
{
    return (int)((const ColorEntry *)a)->b5 - (int)((const ColorEntry *)b)->b5;
}

// Finds the bucket with the largest total pixel count among [0, n_buckets).
static int pick_largest_bucket(Bucket *buckets, int n_buckets, ColorEntry *colors)
{
    int best = -1;
    uint32_t best_count = 0;
    for (int i = 0; i < n_buckets; i++) {
        // A bucket with only one color left can't be split further.
        if (buckets[i].end - buckets[i].start < 2)
            continue;
        uint32_t total = 0;
        for (int j = buckets[i].start; j < buckets[i].end; j++)
            total += colors[j].count;
        if (total > best_count) {
            best_count = total;
            best = i;
        }
    }
    return best;
}

void gif_build_adaptive_palette(uint16_t **frames_abgr1555, int frames_count,
                                int width, int height, uint8_t palette_out[PALETTE_SIZE][3])
{
    uint32_t *hist = (uint32_t *)calloc(HIST_BUCKETS, sizeof(uint32_t));
    if (!hist) {
        // Fallback: shouldn't happen, but if we somehow can't allocate the
        // histogram, produce a flat gray palette rather than crashing.
        for (int i = 0; i < PALETTE_SIZE; i++) {
            palette_out[i][0] = palette_out[i][1] = palette_out[i][2] = (uint8_t)i;
        }
        return;
    }

    int npixels = width * height;
    for (int f = 0; f < frames_count; f++) {
        const uint16_t *px = frames_abgr1555[f];
        for (int i = 0; i < npixels; i++) {
            hist[px[i] & 0x7FFF]++; // low 15 bits = r5|g5<<5|b5<<10, matches bucket index
        }
    }

    // Compact the histogram into a list of populated colors.
    int n_colors = 0;
    for (int i = 0; i < HIST_BUCKETS; i++)
        if (hist[i] > 0)
            n_colors++;

    ColorEntry *colors = (ColorEntry *)malloc(sizeof(ColorEntry) * (n_colors > 0 ? n_colors : 1));
    if (!colors) {
        free(hist);
        for (int i = 0; i < PALETTE_SIZE; i++) {
            palette_out[i][0] = palette_out[i][1] = palette_out[i][2] = (uint8_t)i;
        }
        return;
    }

    int idx = 0;
    for (int i = 0; i < HIST_BUCKETS; i++) {
        if (hist[i] > 0) {
            colors[idx].r5 = i & 0x1F;
            colors[idx].g5 = (i >> 5) & 0x1F;
            colors[idx].b5 = (i >> 10) & 0x1F;
            colors[idx].count = hist[i];
            idx++;
        }
    }
    free(hist);

    if (n_colors <= PALETTE_SIZE) {
        // Fewer distinct colors than palette slots -- use them directly,
        // pad any remaining slots by repeating the last color (harmless;
        // LZW will just never end up using the duplicate indices).
        for (int i = 0; i < PALETTE_SIZE; i++) {
            int c = (i < n_colors) ? i : (n_colors > 0 ? n_colors - 1 : 0);
            if (n_colors == 0) {
                palette_out[i][0] = palette_out[i][1] = palette_out[i][2] = 0;
            } else {
                palette_out[i][0] = LUT5_TO_8[colors[c].r5];
                palette_out[i][1] = LUT5_TO_8[colors[c].g5];
                palette_out[i][2] = LUT5_TO_8[colors[c].b5];
            }
        }
        free(colors);
        return;
    }

    // Median-cut: start with one bucket covering all colors, keep splitting
    // the largest one until we have PALETTE_SIZE buckets.
    Bucket *buckets = (Bucket *)malloc(sizeof(Bucket) * PALETTE_SIZE);
    int n_buckets = 1;
    buckets[0].start = 0;
    buckets[0].end = n_colors;

    while (n_buckets < PALETTE_SIZE) {
        int b = pick_largest_bucket(buckets, n_buckets, colors);
        if (b < 0)
            break; // nothing left that can be split further

        int start = buckets[b].start, end = buckets[b].end;

        // Find the color axis with the largest range in this bucket.
        uint8_t rmin = 255, rmax = 0, gmin = 255, gmax = 0, bmin = 255, bmax = 0;
        for (int i = start; i < end; i++) {
            if (colors[i].r5 < rmin) rmin = colors[i].r5;
            if (colors[i].r5 > rmax) rmax = colors[i].r5;
            if (colors[i].g5 < gmin) gmin = colors[i].g5;
            if (colors[i].g5 > gmax) gmax = colors[i].g5;
            if (colors[i].b5 < bmin) bmin = colors[i].b5;
            if (colors[i].b5 > bmax) bmax = colors[i].b5;
        }
        int rrange = rmax - rmin, grange = gmax - gmin, brange = bmax - bmin;

        int (*cmp)(const void *, const void *) = color_r_cmp;
        if (grange >= rrange && grange >= brange) cmp = color_g_cmp;
        else if (brange >= rrange && brange >= grange) cmp = color_b_cmp;

        qsort(&colors[start], end - start, sizeof(ColorEntry), cmp);

        // Split at the point that balances total pixel count on each side
        // (weighted median), which tends to give better results than a
        // plain index-based median when color popularity is very uneven.
        uint32_t total = 0;
        for (int i = start; i < end; i++)
            total += colors[i].count;
        uint32_t half = total / 2;
        uint32_t running = 0;
        int split = start + 1;
        for (int i = start; i < end; i++) {
            running += colors[i].count;
            if (running >= half) {
                split = i + 1;
                break;
            }
        }
        if (split <= start) split = start + 1;
        if (split >= end) split = end - 1;

        buckets[b].start = start;
        buckets[b].end = split;
        buckets[n_buckets].start = split;
        buckets[n_buckets].end = end;
        n_buckets++;
    }

    // Final palette entry per bucket = count-weighted average color.
    for (int i = 0; i < n_buckets; i++) {
        uint64_t rsum = 0, gsum = 0, bsum = 0, csum = 0;
        for (int j = buckets[i].start; j < buckets[i].end; j++) {
            uint32_t c = colors[j].count;
            rsum += (uint64_t)colors[j].r5 * c;
            gsum += (uint64_t)colors[j].g5 * c;
            bsum += (uint64_t)colors[j].b5 * c;
            csum += c;
        }
        uint8_t r5 = csum ? (uint8_t)(rsum / csum) : 0;
        uint8_t g5 = csum ? (uint8_t)(gsum / csum) : 0;
        uint8_t b5 = csum ? (uint8_t)(bsum / csum) : 0;
        palette_out[i][0] = LUT5_TO_8[r5];
        palette_out[i][1] = LUT5_TO_8[g5];
        palette_out[i][2] = LUT5_TO_8[b5];
    }
    // Shouldn't happen (we only stop early if pick_largest_bucket found
    // nothing splittable, which implies n_colors <= PALETTE_SIZE and we'd
    // have taken the early-return path above) but pad defensively anyway.
    for (int i = n_buckets; i < PALETTE_SIZE; i++) {
        palette_out[i][0] = palette_out[0][0];
        palette_out[i][1] = palette_out[0][1];
        palette_out[i][2] = palette_out[0][2];
    }

    free(buckets);
    free(colors);
}

// Builds gw->nearest_lut: for each coarse 4-bit-per-channel RGB combination,
// the palette index closest to it (by squared distance). Exhaustive but
// only run once per GIF (4096 * 256 comparisons), not per pixel.
static void build_nearest_lut(GifWriter *gw)
{
    for (int r = 0; r < LUT_LEVELS; r++) {
        for (int g = 0; g < LUT_LEVELS; g++) {
            for (int b = 0; b < LUT_LEVELS; b++) {
                int cr = (r * 255) / (LUT_LEVELS - 1);
                int cg = (g * 255) / (LUT_LEVELS - 1);
                int cb = (b * 255) / (LUT_LEVELS - 1);

                int best_idx = 0;
                int best_dist = 1 << 30;
                for (int p = 0; p < PALETTE_SIZE; p++) {
                    int dr = cr - gw->palette[p][0];
                    int dg = cg - gw->palette[p][1];
                    int db = cb - gw->palette[p][2];
                    int dist = dr * dr + dg * dg + db * db;
                    if (dist < best_dist) {
                        best_dist = dist;
                        best_idx = p;
                    }
                }
                int lut_index = (r * LUT_LEVELS + g) * LUT_LEVELS + b;
                gw->nearest_lut[lut_index] = (uint8_t)best_idx;
            }
        }
    }
}

static inline uint8_t nearest_palette_index(const GifWriter *gw, int r, int g, int b)
{
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    int ri = r * (LUT_LEVELS - 1) / 255;
    int gi = g * (LUT_LEVELS - 1) / 255;
    int bi = b * (LUT_LEVELS - 1) / 255;
    return gw->nearest_lut[(ri * LUT_LEVELS + gi) * LUT_LEVELS + bi];
}

// ---- Low level byte/bit writers ---------------------------------------

static void put_u16le(FILE *fp, uint16_t v)
{
    uint8_t b[2] = { (uint8_t)(v & 0xFF), (uint8_t)((v >> 8) & 0xFF) };
    fwrite(b, 1, 2, fp);
}

typedef struct {
    FILE *fp;
    uint8_t buf[255];
    int len;
} SubBlockWriter;

static void sbw_init(SubBlockWriter *w, FILE *fp) { w->fp = fp; w->len = 0; }

static void sbw_flush(SubBlockWriter *w)
{
    if (w->len > 0) {
        uint8_t sz = (uint8_t)w->len;
        fwrite(&sz, 1, 1, w->fp);
        fwrite(w->buf, 1, w->len, w->fp);
        w->len = 0;
    }
}

static void sbw_put_byte(SubBlockWriter *w, uint8_t b)
{
    w->buf[w->len++] = b;
    if (w->len == 255)
        sbw_flush(w);
}

static void sbw_terminate(SubBlockWriter *w)
{
    sbw_flush(w);
    uint8_t zero = 0;
    fwrite(&zero, 1, 1, w->fp);
}

typedef struct {
    SubBlockWriter *sbw;
    uint32_t bitbuf;
    int bitcount;
} BitWriter;

static void bw_init(BitWriter *bw, SubBlockWriter *sbw)
{
    bw->sbw = sbw;
    bw->bitbuf = 0;
    bw->bitcount = 0;
}

static void bw_write_code(BitWriter *bw, int code, int code_bits)
{
    bw->bitbuf |= ((uint32_t)code) << bw->bitcount;
    bw->bitcount += code_bits;
    while (bw->bitcount >= 8) {
        sbw_put_byte(bw->sbw, (uint8_t)(bw->bitbuf & 0xFF));
        bw->bitbuf >>= 8;
        bw->bitcount -= 8;
    }
}

static void bw_flush(BitWriter *bw)
{
    if (bw->bitcount > 0) {
        sbw_put_byte(bw->sbw, (uint8_t)(bw->bitbuf & 0xFF));
        bw->bitbuf = 0;
        bw->bitcount = 0;
    }
}

// ---- LZW dictionary (open addressing hash table) -----------------------

typedef struct {
    int32_t key[CODE_TABLE_SZ];
    int16_t code[CODE_TABLE_SZ];
} LzwTable;

static void lzw_table_clear(LzwTable *t)
{
    for (int i = 0; i < CODE_TABLE_SZ; i++)
        t->key[i] = -1;
}

static inline uint32_t lzw_hash(int32_t key)
{
    return ((uint32_t)key * 2654435761u) & CODE_TABLE_MASK;
}

static int lzw_lookup_or_insert(LzwTable *t, int prefix, uint8_t byte, int insert_code)
{
    int32_t key = (prefix << 8) | byte;
    uint32_t h = lzw_hash(key);
    for (;;) {
        if (t->key[h] == -1) {
            if (insert_code >= 0) {
                t->key[h] = key;
                t->code[h] = (int16_t)insert_code;
            }
            return -1;
        }
        if (t->key[h] == key)
            return t->code[h];
        h = (h + 1) & CODE_TABLE_MASK;
    }
}

// A single reusable instance instead of malloc/free on every single frame
// (60 times per GIF): this struct never changes size, so there's nothing to
// gain from heap allocation and something to lose (allocator overhead, and
// heap fragmentation risk on a tiny embedded heap). lzw_table_clear() at the
// start of every encode call resets it to a known-empty state either way.
static LzwTable g_lzw_table;

static void lzw_encode(FILE *fp, const uint8_t *indices, int npixels)
{
    const int min_code_size = 8; // 256 colors
    const int clear_code = 1 << min_code_size;
    const int eoi_code   = clear_code + 1;
    int next_code = eoi_code + 1;
    int code_bits = min_code_size + 1;

    SubBlockWriter sbw; sbw_init(&sbw, fp);
    BitWriter bw; bw_init(&bw, &sbw);

    LzwTable *table = &g_lzw_table;
    lzw_table_clear(table);

    bw_write_code(&bw, clear_code, code_bits);

    int prefix = indices[0];
    for (int i = 1; i < npixels; i++) {
        uint8_t byte = indices[i];
        // Look up only -- do NOT insert yet. The decoder only learns about a
        // new dictionary entry once it has decoded the code that follows it,
        // so the encoder must bump code_bits (if needed) and register the
        // new entry *before* incrementing next_code, using next_code's
        // current (pre-increment) value for the threshold check.
        int existing = lzw_lookup_or_insert(table, prefix, byte, -1);
        if (existing >= 0) {
            prefix = existing;
            continue;
        }
        bw_write_code(&bw, prefix, code_bits);
        if (next_code >= (1 << code_bits) && code_bits < MAX_CODE_BITS) {
            code_bits++;
        }
        lzw_lookup_or_insert(table, prefix, byte, next_code);
        next_code++;
        if (next_code >= (1 << MAX_CODE_BITS)) {
            bw_write_code(&bw, clear_code, code_bits);
            lzw_table_clear(table);
            next_code = eoi_code + 1;
            code_bits = min_code_size + 1;
        }
        prefix = byte;
    }
    bw_write_code(&bw, prefix, code_bits);
    bw_write_code(&bw, eoi_code, code_bits);
    bw_flush(&bw);
    sbw_terminate(&sbw);
}

// ---- Public API ---------------------------------------------------------

int gif_start(GifWriter *gw, const char *path, int width, int height,
              int delay_cs, int loop, const uint8_t palette[PALETTE_SIZE][3])
{
    gw->fp = fopen(path, "wb");
    if (!gw->fp)
        return 0;

    gw->width = width;
    gw->height = height;
    gw->delay_cs = delay_cs;
    gw->frame_count = 0;
    memcpy(gw->palette, palette, sizeof(gw->palette));
    build_nearest_lut(gw);

    fwrite("GIF89a", 1, 6, gw->fp);

    put_u16le(gw->fp, (uint16_t)width);
    put_u16le(gw->fp, (uint16_t)height);
    uint8_t packed = 0xF7; // global color table, 256 entries, color res 7
    fwrite(&packed, 1, 1, gw->fp);
    uint8_t bg_index = 0, aspect = 0;
    fwrite(&bg_index, 1, 1, gw->fp);
    fwrite(&aspect, 1, 1, gw->fp);

    fwrite(gw->palette, 3, PALETTE_SIZE, gw->fp);

    uint8_t app_ext[] = {
        0x21, 0xFF, 0x0B,
        'N','E','T','S','C','A','P','E','2','.','0',
        0x03, 0x01,
        (uint8_t)(loop & 0xFF), (uint8_t)((loop >> 8) & 0xFF),
        0x00
    };
    fwrite(app_ext, 1, sizeof(app_ext), gw->fp);

    return 1;
}

// Reusable scratch buffers for gif_add_frame(), grown on demand instead of
// malloc/free on every single frame. In this app the resolution never
// changes between frames (always 256x192), so in practice these are
// allocated exactly once and never touched again after the first frame.
static uint8_t *g_indices = NULL;
static int g_indices_capacity = 0;
static int *g_err_curr = NULL;
static int *g_err_next = NULL;
static int g_err_width_capacity = 0;

static void ensure_frame_scratch(int width, int height)
{
    int npixels = width * height;
    if (npixels > g_indices_capacity) {
        free(g_indices);
        g_indices = (uint8_t *)malloc(npixels);
        g_indices_capacity = npixels;
    }
    if (width > g_err_width_capacity) {
        free(g_err_curr);
        free(g_err_next);
        g_err_curr = (int *)malloc(sizeof(int) * width * 3);
        g_err_next = (int *)malloc(sizeof(int) * width * 3);
        g_err_width_capacity = width;
    }
}

void gif_add_frame(GifWriter *gw, const uint16_t *pixels_abgr1555)
{
    int width = gw->width, height = gw->height;
    int npixels = width * height;

    ensure_frame_scratch(width, height);
    uint8_t *indices = g_indices;

    // Floyd-Steinberg dithering. err_curr holds error carried into the row
    // we're about to process (from the row above); err_next accumulates
    // error to hand off to the row after this one. Each holds per-pixel
    // (r,g,b) error as three interleaved ints. These buffers are reused
    // across frames now, so they need an explicit zero here -- a fresh
    // malloc/calloc used to guarantee this, a reused buffer doesn't.
    int *err_curr = g_err_curr;
    int *err_next = g_err_next;
    memset(err_curr, 0, (size_t)width * 3 * sizeof(int));
    memset(err_next, 0, (size_t)width * 3 * sizeof(int));

    for (int y = 0; y < height; y++) {
        for (int x = 0; x < width; x++) {
            uint8_t r, g, b;
            unpack_abgr1555(pixels_abgr1555[y * width + x], &r, &g, &b);

            int dr = (int)r + err_curr[x * 3 + 0];
            int dg = (int)g + err_curr[x * 3 + 1];
            int db = (int)b + err_curr[x * 3 + 2];

            uint8_t idx = nearest_palette_index(gw, dr, dg, db);
            indices[y * width + x] = idx;

            int er = dr - gw->palette[idx][0];
            int eg = dg - gw->palette[idx][1];
            int eb = db - gw->palette[idx][2];

            // Standard Floyd-Steinberg weights (right 7/16, below-left 3/16,
            // below 5/16, below-right 1/16).
            if (x + 1 < width) {
                err_curr[(x + 1) * 3 + 0] += (er * 7) / 16;
                err_curr[(x + 1) * 3 + 1] += (eg * 7) / 16;
                err_curr[(x + 1) * 3 + 2] += (eb * 7) / 16;

                err_next[(x + 1) * 3 + 0] += (er * 1) / 16;
                err_next[(x + 1) * 3 + 1] += (eg * 1) / 16;
                err_next[(x + 1) * 3 + 2] += (eb * 1) / 16;
            }
            if (x > 0) {
                err_next[(x - 1) * 3 + 0] += (er * 3) / 16;
                err_next[(x - 1) * 3 + 1] += (eg * 3) / 16;
                err_next[(x - 1) * 3 + 2] += (eb * 3) / 16;
            }
            err_next[x * 3 + 0] += (er * 5) / 16;
            err_next[x * 3 + 1] += (eg * 5) / 16;
            err_next[x * 3 + 2] += (eb * 5) / 16;
        }

        // Next row's incoming error becomes this row's err_next; reset
        // err_next to accumulate fresh for the row after that.
        memcpy(err_curr, err_next, (size_t)width * 3 * sizeof(int));
        memset(err_next, 0, (size_t)width * 3 * sizeof(int));
    }

    uint8_t gce[] = {
        0x21, 0xF9, 0x04,
        0x04,
        (uint8_t)(gw->delay_cs & 0xFF), (uint8_t)((gw->delay_cs >> 8) & 0xFF),
        0x00,
        0x00
    };
    fwrite(gce, 1, sizeof(gce), gw->fp);

    uint8_t img_desc_start = 0x2C;
    fwrite(&img_desc_start, 1, 1, gw->fp);
    put_u16le(gw->fp, 0);
    put_u16le(gw->fp, 0);
    put_u16le(gw->fp, (uint16_t)width);
    put_u16le(gw->fp, (uint16_t)height);
    uint8_t img_packed = 0x00;
    fwrite(&img_packed, 1, 1, gw->fp);

    uint8_t min_code_size = 8;
    fwrite(&min_code_size, 1, 1, gw->fp);
    lzw_encode(gw->fp, indices, npixels);

    gw->frame_count++;
}

void gif_close(GifWriter *gw)
{
    uint8_t trailer = 0x3B;
    fwrite(&trailer, 1, 1, gw->fp);
    fclose(gw->fp);
}
