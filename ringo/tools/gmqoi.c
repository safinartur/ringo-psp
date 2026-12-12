// GameMaker custom QOI -> RGBA (same algorithm as Butterscotch src/image/image_decoder.c)
#include <stdint.h>
#include <stddef.h>
static inline uint8_t sx(uint32_t v, int bits) { uint32_t m = 1U << (bits - 1); return (uint8_t)((v ^ m) - m); }
#define PACK(r,g,b,a) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(r))
// data points at "fioq"; out must hold w*h*4 bytes. Returns number of pixels written, or -1.
long gmqoi_decode(const uint8_t* data, size_t size, uint32_t* out, size_t outPixels) {
    if (size < 12 || data[0] != 'f' || data[1] != 'i' || data[2] != 'o' || data[3] != 'q') return -1;
    uint32_t length = data[8] | (data[9] << 8) | (data[10] << 16) | ((uint32_t) data[11] << 24);
    if (12 + (size_t) length > size) return -1;
    const uint8_t* p = data + 12; const uint8_t* e = p + length;
    uint32_t* raw = out; uint32_t* rawEnd = out + outPixels;
    uint32_t index[64] = {0};
    uint8_t r = 0, g = 0, b = 0, a = 255; uint32_t c = PACK(r, g, b, a);
    while (raw < rawEnd && p < e) {
        uint8_t b1 = *p++;
        if ((b1 & 0xC0) == 0x00) { c = index[b1 & 0x3F]; r = c & 255; g = (c >> 8) & 255; b = (c >> 16) & 255; a = c >> 24; *raw++ = c; }
        else if ((b1 & 0xE0) == 0x40) { size_t run = (b1 & 0x1F) + 1; while (run-- && raw < rawEnd) *raw++ = c; }
        else if ((b1 & 0xE0) == 0x60) { uint8_t b2 = *p++; size_t run = (((b1 & 0x1F) << 8) | b2) + 33; while (run-- && raw < rawEnd) *raw++ = c; }
        else if ((b1 & 0xC0) == 0x80) { r += sx((b1 >> 4) & 3, 2); g += sx((b1 >> 2) & 3, 2); b += sx(b1 & 3, 2); c = PACK(r,g,b,a); index[(r^g^b^a) & 63] = c; *raw++ = c; }
        else if ((b1 & 0xE0) == 0xC0) { uint8_t b2 = *p++; uint32_t m = ((uint32_t) b1 << 8) | b2; r += sx((m >> 8) & 0x1F, 5); g += sx((m >> 4) & 0x0F, 4); b += sx(m & 0x0F, 4); c = PACK(r,g,b,a); index[(r^g^b^a) & 63] = c; *raw++ = c; }
        else if ((b1 & 0xF0) == 0xE0) { uint8_t b2 = *p++; uint8_t b3 = *p++; uint32_t m = ((uint32_t) b1 << 16) | ((uint32_t) b2 << 8) | b3; r += sx((m >> 15) & 0x1F, 5); g += sx((m >> 10) & 0x1F, 5); b += sx((m >> 5) & 0x1F, 5); a += sx(m & 0x1F, 5); c = PACK(r,g,b,a); index[(r^g^b^a) & 63] = c; *raw++ = c; }
        else { if (b1 & 8) r = *p++; if (b1 & 4) g = *p++; if (b1 & 2) b = *p++; if (b1 & 1) a = *p++; c = PACK(r,g,b,a); index[(r^g^b^a) & 63] = c; *raw++ = c; }
    }
    return (long) (raw - out);
}
