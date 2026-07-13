// png_writer.c
// See png_writer.h. Standard PNG chunk structure + zlib stream wrapping
// uncompressed DEFLATE "stored" blocks (no real compression, see header
// comment for why that's an acceptable trade here).

#include "png_writer.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- CRC-32 (as used by PNG chunk checksums and zip) --------------------

static uint32_t crc32_table[256];
static int crc32_table_ready = 0;

static void crc32_init(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int j = 0; j < 8; j++)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc32_table[i] = c;
    }
    crc32_table_ready = 1;
}

// Computes the CRC-32 over `type` (4 bytes) followed by `data` (len bytes),
// which is exactly what a PNG chunk's CRC covers.
static uint32_t crc32_chunk(const char *type, const uint8_t *data, uint32_t len)
{
    if (!crc32_table_ready) crc32_init();
    uint32_t crc = 0xFFFFFFFFu;
    for (int i = 0; i < 4; i++)
        crc = crc32_table[(crc ^ (uint8_t)type[i]) & 0xFF] ^ (crc >> 8);
    for (uint32_t i = 0; i < len; i++)
        crc = crc32_table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

// ---- Adler-32 (zlib stream checksum) -------------------------------------

static uint32_t adler32(const uint8_t *data, uint32_t len)
{
    uint32_t a = 1, b = 0;
    const uint32_t MOD = 65521;
    uint32_t i = 0;
    while (i < len) {
        uint32_t chunk = (len - i < 5552) ? (len - i) : 5552; // stay below overflow before mod
        for (uint32_t j = 0; j < chunk; j++) {
            a += data[i + j];
            b += a;
        }
        a %= MOD;
        b %= MOD;
        i += chunk;
    }
    return (b << 16) | a;
}

// ---- zlib stream (uncompressed DEFLATE stored blocks) --------------------

// Wraps raw_data in a minimal valid zlib stream: 2-byte header, one or more
// DEFLATE "stored" (uncompressed) blocks, then a big-endian Adler-32 of
// raw_data. Returns a malloc'd buffer (caller frees) and its length.
static uint8_t *build_zlib_stream(const uint8_t *raw_data, uint32_t raw_len, uint32_t *out_len)
{
    uint32_t num_blocks = (raw_len + 65534) / 65535;
    if (num_blocks == 0) num_blocks = 1; // still need one (possibly empty) block

    uint32_t total = 2 + num_blocks * 5 + raw_len + 4;
    uint8_t *buf = (uint8_t *)malloc(total);
    uint32_t pos = 0;

    buf[pos++] = 0x78; // CMF: deflate, 32K window
    buf[pos++] = 0x01; // FLG: no preset dictionary (0x7801 is a multiple of 31, as required)

    uint32_t remaining = raw_len;
    uint32_t offset = 0;
    for (uint32_t i = 0; i < num_blocks; i++) {
        uint32_t block_len = (remaining > 65535) ? 65535 : remaining;
        uint8_t bfinal = (i == num_blocks - 1) ? 1 : 0;
        buf[pos++] = bfinal; // BFINAL in bit0, BTYPE=00 (stored) in bits1-2, rest padding
        uint16_t len16 = (uint16_t)block_len;
        uint16_t nlen16 = (uint16_t)(~len16);
        buf[pos++] = (uint8_t)(len16 & 0xFF);
        buf[pos++] = (uint8_t)((len16 >> 8) & 0xFF);
        buf[pos++] = (uint8_t)(nlen16 & 0xFF);
        buf[pos++] = (uint8_t)((nlen16 >> 8) & 0xFF);
        memcpy(buf + pos, raw_data + offset, block_len);
        pos += block_len;
        offset += block_len;
        remaining -= block_len;
    }

    uint32_t ad = adler32(raw_data, raw_len);
    buf[pos++] = (uint8_t)((ad >> 24) & 0xFF);
    buf[pos++] = (uint8_t)((ad >> 16) & 0xFF);
    buf[pos++] = (uint8_t)((ad >> 8) & 0xFF);
    buf[pos++] = (uint8_t)(ad & 0xFF);

    *out_len = pos;
    return buf;
}

// ---- PNG chunk writing ----------------------------------------------------

static void write_be32(FILE *fp, uint32_t v)
{
    uint8_t b[4] = {
        (uint8_t)((v >> 24) & 0xFF), (uint8_t)((v >> 16) & 0xFF),
        (uint8_t)((v >> 8) & 0xFF), (uint8_t)(v & 0xFF)
    };
    fwrite(b, 1, 4, fp);
}

static void write_chunk(FILE *fp, const char *type, const uint8_t *data, uint32_t len)
{
    write_be32(fp, len);
    fwrite(type, 1, 4, fp);
    if (len > 0)
        fwrite(data, 1, len, fp);
    write_be32(fp, crc32_chunk(type, data, len));
}

// ---- Public API ------------------------------------------------------------

int png_write(const char *path, const uint16_t *pixels_abgr1555, int width, int height)
{
    // Build the raw (pre-zlib) scanline data: each row is a filter-type
    // byte (0 = None, i.e. no per-scanline prediction) followed by 8-bit
    // RGB triples for every pixel in that row.
    uint32_t raw_len = (uint32_t)height * (1 + width * 3);
    uint8_t *raw = (uint8_t *)malloc(raw_len);
    if (!raw) return 0;

    uint32_t pos = 0;
    for (int y = 0; y < height; y++) {
        raw[pos++] = 0; // filter type: None
        for (int x = 0; x < width; x++) {
            uint16_t px = pixels_abgr1555[y * width + x];
            uint8_t r5 = px & 0x1F, g5 = (px >> 5) & 0x1F, b5 = (px >> 10) & 0x1F;
            raw[pos++] = (uint8_t)((r5 * 255) / 31);
            raw[pos++] = (uint8_t)((g5 * 255) / 31);
            raw[pos++] = (uint8_t)((b5 * 255) / 31);
        }
    }

    uint32_t idat_len;
    uint8_t *idat = build_zlib_stream(raw, raw_len, &idat_len);
    free(raw);
    if (!idat) return 0;

    FILE *fp = fopen(path, "wb");
    if (!fp) {
        free(idat);
        return 0;
    }

    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    fwrite(sig, 1, 8, fp);

    uint8_t ihdr[13];
    ihdr[0] = (uint8_t)((width >> 24) & 0xFF);
    ihdr[1] = (uint8_t)((width >> 16) & 0xFF);
    ihdr[2] = (uint8_t)((width >> 8) & 0xFF);
    ihdr[3] = (uint8_t)(width & 0xFF);
    ihdr[4] = (uint8_t)((height >> 24) & 0xFF);
    ihdr[5] = (uint8_t)((height >> 16) & 0xFF);
    ihdr[6] = (uint8_t)((height >> 8) & 0xFF);
    ihdr[7] = (uint8_t)(height & 0xFF);
    ihdr[8] = 8;  // bit depth
    ihdr[9] = 2;  // color type: truecolor RGB (no alpha)
    ihdr[10] = 0; // compression method (always 0)
    ihdr[11] = 0; // filter method (always 0)
    ihdr[12] = 0; // interlace method: none

    write_chunk(fp, "IHDR", ihdr, 13);
    write_chunk(fp, "IDAT", idat, idat_len);
    write_chunk(fp, "IEND", NULL, 0);

    free(idat);
    fclose(fp);
    return 1;
}
