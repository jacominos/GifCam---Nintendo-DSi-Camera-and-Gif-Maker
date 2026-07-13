// gif_decoder.c
// See gif_decoder.h for usage. Standard GIF89a parsing + LZW decompression
// (non-interlaced, global color table only -- everything gif_encoder.c
// itself produces, and the common case for GIFs in general).

#include "gif_decoder.h"
#include <stdlib.h>
#include <string.h>

#define MAX_CODE_BITS 12
#define MAX_CODES     4096

static uint16_t get_u16le(FILE *fp)
{
    uint8_t b[2];
    fread(b, 1, 2, fp);
    return (uint16_t)(b[0] | (b[1] << 8));
}

// Reads one GIF "data sub-block" chain (each prefixed by a length byte,
// terminated by a zero-length one) into a growable buffer. Returns the
// total byte count; *out_buf is malloc'd by this function (caller frees).
static int read_sub_blocks(FILE *fp, uint8_t **out_buf)
{
    size_t cap = 512;
    uint8_t *buf = (uint8_t *)malloc(cap);
    size_t len = 0;

    for (;;) {
        uint8_t size;
        if (fread(&size, 1, 1, fp) != 1) break;
        if (size == 0) break;
        if (len + size > cap) {
            while (len + size > cap) cap *= 2;
            buf = (uint8_t *)realloc(buf, cap);
        }
        fread(buf + len, 1, size, fp);
        len += size;
    }

    *out_buf = buf;
    return (int)len;
}

// Skips one sub-block chain without keeping the data (used for extension
// blocks we don't care about, e.g. the NETSCAPE loop extension).
static void skip_sub_blocks(FILE *fp)
{
    for (;;) {
        uint8_t size;
        if (fread(&size, 1, 1, fp) != 1) return;
        if (size == 0) return;
        fseek(fp, size, SEEK_CUR);
    }
}

int gif_reader_open(GifReader *gr, const char *path)
{
    gr->fp = fopen(path, "rb");
    if (!gr->fp)
        return 0;

    char sig[6];
    if (fread(sig, 1, 6, gr->fp) != 6 || memcmp(sig, "GIF89a", 6) != 0) {
        // Be lenient about GIF87a too, just in case.
        if (memcmp(sig, "GIF", 3) != 0) {
            fclose(gr->fp);
            return 0;
        }
    }

    gr->width = get_u16le(gr->fp);
    gr->height = get_u16le(gr->fp);

    uint8_t packed;
    fread(&packed, 1, 1, gr->fp);
    int gct_flag = (packed >> 7) & 1;
    int gct_size = 2 << (packed & 0x07); // 2^(N+1)

    fseek(gr->fp, 2, SEEK_CUR); // background color index, aspect ratio

    if (!gct_flag) {
        // We don't support local-only color tables (gif_encoder.c always
        // writes a global one, so this is fine for our own files).
        fclose(gr->fp);
        return 0;
    }

    memset(gr->palette, 0, sizeof(gr->palette));
    for (int i = 0; i < gct_size && i < 256; i++)
        fread(gr->palette[i], 1, 3, gr->fp);

    gr->first_frame_pos = ftell(gr->fp);
    return 1;
}

void gif_reader_rewind(GifReader *gr)
{
    fseek(gr->fp, gr->first_frame_pos, SEEK_SET);
}

// Standard GIF LZW decompression. codes come from a bitstream packed
// LSB-first (as produced by gif_encoder.c and virtually all GIF encoders).
static void lzw_decode(const uint8_t *data, int data_len, uint8_t *out_indices, int out_pixels)
{
    const int min_code_size = 8;
    const int clear_code = 1 << min_code_size;   // 256
    const int eoi_code = clear_code + 1;          // 257

    // dict[code] = pointer into a flat buffer + length, rebuilt each Clear.
    static uint8_t *dict_data[MAX_CODES];
    static int dict_len[MAX_CODES];
    static uint8_t suffix_buf[MAX_CODES]; // suffix_buf[code] = last byte of that code's string

    int next_code, code_size;
    int bitpos = 0;
    int out_pos = 0;
    int prev_code = -1;

    // Re-initializes the dictionary's first `clear_code` entries (the
    // literal single-byte codes) and resets bookkeeping. Called at start
    // and on every Clear code.
    #define RESET_DICT() do { \
        for (int i = 0; i < clear_code; i++) { \
            suffix_buf[i] = (uint8_t)i; \
            dict_len[i] = 1; \
        } \
        next_code = eoi_code + 1; \
        code_size = min_code_size + 1; \
        prev_code = -1; \
    } while (0)

    RESET_DICT();

    // Small per-call scratch buffer for reconstructing a code's full pixel
    // string (walked backwards via a linked "prefix" chain, then reversed).
    static uint8_t scratch[MAX_CODES];
    static int16_t prefix_of[MAX_CODES]; // prefix_of[code] = code of the
                                          // string this one extends, or -1

    while (out_pos < out_pixels) {
        if (code_size == min_code_size + 1 && prev_code == -1) {
            // no-op branch kept for clarity; codes are read below regardless
        }

        // Read one code_size-bit code, LSB-first, from the byte stream.
        int code = 0;
        for (int i = 0; i < code_size; i++) {
            int byte_idx = (bitpos + i) >> 3;
            int bit_idx = (bitpos + i) & 7;
            if (byte_idx >= data_len) { code = eoi_code; break; }
            int bit = (data[byte_idx] >> bit_idx) & 1;
            code |= bit << i;
        }
        bitpos += code_size;

        if (code == clear_code) {
            RESET_DICT();
            continue;
        }
        if (code == eoi_code) {
            break;
        }

        // Reconstruct this code's pixel string. For codes < clear_code
        // it's just the single literal byte. For dictionary codes, walk
        // the prefix chain (built below) and reverse it into scratch.
        int len;
        const uint8_t *str;
        uint8_t single[1];

        if (code < clear_code) {
            single[0] = suffix_buf[code];
            str = single;
            len = 1;
        } else if (code < next_code) {
            int c = code, n = 0;
            while (c >= 0) {
                scratch[n++] = suffix_buf[c];
                c = (c < clear_code) ? -1 : prefix_of[c];
            }
            // scratch currently holds the string reversed; flip it.
            for (int i = 0; i < n / 2; i++) {
                uint8_t t = scratch[i];
                scratch[i] = scratch[n - 1 - i];
                scratch[n - 1 - i] = t;
            }
            str = scratch;
            len = n;
        } else if (code == next_code && prev_code >= 0) {
            // Special case required by the GIF spec: a code equal to the
            // next one about to be defined means "previous string + its
            // own first character".
            int c = prev_code, n = 0;
            while (c >= 0) {
                scratch[n++] = suffix_buf[c];
                c = (c < clear_code) ? -1 : prefix_of[c];
            }
            for (int i = 0; i < n / 2; i++) {
                uint8_t t = scratch[i];
                scratch[i] = scratch[n - 1 - i];
                scratch[n - 1 - i] = t;
            }
            // append first char of prev's string again
            scratch[n] = scratch[0];
            str = scratch;
            len = n + 1;
        } else {
            // Corrupt stream -- bail out gracefully rather than crash.
            break;
        }

        for (int i = 0; i < len && out_pos < out_pixels; i++)
            out_indices[out_pos++] = str[i];

        if (prev_code >= 0 && next_code < MAX_CODES) {
            prefix_of[next_code] = (int16_t)prev_code;
            suffix_buf[next_code] = str[0];
            next_code++;
            if (next_code == (1 << code_size) && code_size < MAX_CODE_BITS)
                code_size++;
        }
        prev_code = code;
    }

    (void)dict_data; (void)dict_len; // unused in this flattened approach
    #undef RESET_DICT
}

int gif_reader_next_frame(GifReader *gr, uint16_t *out_abgr1555, int *out_delay_cs)
{
    int delay_cs = 4; // sensible fallback if no GCE is present
    int npixels = gr->width * gr->height;

    for (;;) {
        int marker = fgetc(gr->fp);
        if (marker == EOF) {
            gif_reader_rewind(gr);
            marker = fgetc(gr->fp);
            if (marker == EOF)
                return 0; // truly empty/corrupt file
        }

        if (marker == 0x21) { // extension
            int label = fgetc(gr->fp);
            if (label == 0xF9) { // Graphic Control Extension
                // Layout after the 0x21,0xF9 already consumed above:
                // size(1)=0x04, disposal flags(1), delay lo/hi(2),
                // transparent index(1), block terminator(1) = 6 bytes.
                uint8_t block[6];
                fread(block, 1, 6, gr->fp);
                delay_cs = block[2] | (block[3] << 8);
            } else {
                skip_sub_blocks(gr->fp);
            }
            continue;
        }

        if (marker == 0x2C) { // Image Descriptor
            fseek(gr->fp, 8, SEEK_CUR); // left,top,width,height
            uint8_t img_packed;
            fread(&img_packed, 1, 1, gr->fp);
            if (img_packed & 0x80) {
                // Local color table present -- not supported, skip its size.
                int lct_size = 2 << (img_packed & 0x07);
                fseek(gr->fp, lct_size * 3, SEEK_CUR);
            }

            uint8_t min_code_size;
            fread(&min_code_size, 1, 1, gr->fp);

            uint8_t *data;
            int data_len = read_sub_blocks(gr->fp, &data);

            uint8_t *indices = (uint8_t *)malloc(npixels);
            lzw_decode(data, data_len, indices, npixels);
            free(data);

            for (int i = 0; i < npixels; i++) {
                uint8_t idx = indices[i];
                uint8_t r = gr->palette[idx][0];
                uint8_t g = gr->palette[idx][1];
                uint8_t b = gr->palette[idx][2];
                uint16_t r5 = r >> 3, g5 = g >> 3, b5 = b >> 3;
                out_abgr1555[i] = (uint16_t)(0x8000 | (b5 << 10) | (g5 << 5) | r5);
            }
            free(indices);

            *out_delay_cs = delay_cs;
            return 1;
        }

        if (marker == 0x3B) { // Trailer -- loop back for continuous playback
            gif_reader_rewind(gr);
            continue;
        }

        // Anything else unexpected: try to keep going rather than lock up.
    }
}

void gif_reader_close(GifReader *gr)
{
    if (gr->fp) fclose(gr->fp);
    gr->fp = NULL;
}
