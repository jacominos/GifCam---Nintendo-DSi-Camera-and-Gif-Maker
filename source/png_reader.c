// png_reader.c
// See png_reader.h for scope/limitations.

#include "png_reader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// Reads exactly `len` bytes into a freshly malloc'd buffer. Returns NULL on
// short read.
static uint8_t *read_exact(FILE *fp, uint32_t len)
{
    uint8_t *buf = (uint8_t *)malloc(len > 0 ? len : 1);
    if (!buf) return NULL;
    if (len > 0 && fread(buf, 1, len, fp) != len) {
        free(buf);
        return NULL;
    }
    return buf;
}

int png_read(const char *path, uint16_t *out_abgr1555, int max_pixels,
             int *out_width, int *out_height)
{
    FILE *fp = fopen(path, "rb");
    if (!fp) return 0;

    uint8_t sig[8];
    if (fread(sig, 1, 8, fp) != 8) { fclose(fp); return 0; }
    static const uint8_t expected_sig[8] = {0x89,'P','N','G',0x0D,0x0A,0x1A,0x0A};
    if (memcmp(sig, expected_sig, 8) != 0) { fclose(fp); return 0; }

    int width = 0, height = 0;
    int color_type = -1, bit_depth = -1;
    uint8_t *idat = NULL;
    uint32_t idat_len = 0;

    for (;;) {
        uint8_t len_bytes[4];
        if (fread(len_bytes, 1, 4, fp) != 4) break; // EOF, done reading chunks
        uint32_t chunk_len = get_be32(len_bytes);

        char type[5] = {0, 0, 0, 0, 0};
        if (fread(type, 1, 4, fp) != 4) break;

        if (strcmp(type, "IHDR") == 0) {
            uint8_t *data = read_exact(fp, chunk_len);
            if (!data || chunk_len < 13) { free(data); fclose(fp); free(idat); return 0; }
            width = (int)get_be32(data);
            height = (int)get_be32(data + 4);
            bit_depth = data[8];
            color_type = data[9];
            free(data);
        } else if (strcmp(type, "IDAT") == 0) {
            // Our own writer always emits exactly one IDAT chunk, but
            // concatenate defensively in case that ever changes.
            uint8_t *data = read_exact(fp, chunk_len);
            if (!data) { fclose(fp); free(idat); return 0; }
            uint8_t *grown = (uint8_t *)realloc(idat, idat_len + chunk_len);
            if (!grown) { free(data); free(idat); fclose(fp); return 0; }
            idat = grown;
            memcpy(idat + idat_len, data, chunk_len);
            idat_len += chunk_len;
            free(data);
        } else if (strcmp(type, "IEND") == 0) {
            fseek(fp, chunk_len, SEEK_CUR);
            fseek(fp, 4, SEEK_CUR); // CRC
            break;
        } else {
            fseek(fp, chunk_len, SEEK_CUR); // skip chunk data we don't need
        }
        fseek(fp, 4, SEEK_CUR); // CRC (not re-verified on read -- these are
                                 // our own just-written files, not
                                 // untrusted input)
    }
    fclose(fp);

    if (width <= 0 || height <= 0 || width * height > max_pixels ||
        bit_depth != 8 || color_type != 2 || !idat) {
        free(idat);
        return 0; // unsupported or malformed for what this reader handles
    }

    // --- Inflate the zlib stream, stored blocks only (see file header) ---
    uint32_t raw_len = (uint32_t)height * (1 + width * 3);
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) { free(idat); return 0; }

    uint32_t pos = 2; // skip 2-byte zlib header
    uint32_t raw_pos = 0;
    int ok = 1;
    for (;;) {
        if (pos + 5 > idat_len) { ok = 0; break; }
        uint8_t block_header = idat[pos++];
        int bfinal = block_header & 1;
        int btype = (block_header >> 1) & 3;
        if (btype != 0) { ok = 0; break; } // only "stored" blocks supported
        uint16_t block_len = (uint16_t)(idat[pos] | (idat[pos + 1] << 8));
        pos += 4; // LEN + NLEN (NLEN not re-verified)
        if (pos + block_len > idat_len || raw_pos + block_len > raw_len) { ok = 0; break; }
        memcpy(raw + raw_pos, idat + pos, block_len);
        pos += block_len;
        raw_pos += block_len;
        if (bfinal) break;
    }
    free(idat);

    if (!ok || raw_pos != raw_len) {
        free(raw);
        return 0;
    }

    // --- Un-filter each scanline (only filter type 0 = None supported) ---
    uint32_t rpos = 0;
    for (int y = 0; y < height; y++) {
        uint8_t filter_type = raw[rpos++];
        if (filter_type != 0) { free(raw); return 0; }
        for (int x = 0; x < width; x++) {
            uint8_t r = raw[rpos++], g = raw[rpos++], b = raw[rpos++];
            uint16_t r5 = r >> 3, g5 = g >> 3, b5 = b >> 3;
            out_abgr1555[y * width + x] = (uint16_t)(0x8000 | (b5 << 10) | (g5 << 5) | r5);
        }
    }
    free(raw);

    *out_width = width;
    *out_height = height;
    return 1;
}
