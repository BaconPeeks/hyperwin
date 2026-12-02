/* Shared pixel-format and pixel-store size math for HwGL host and guest. */
#ifndef HYPERWIN_HW_GL_PIXEL_H
#define HYPERWIN_HW_GL_PIXEL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct hwgl_pixel_store {
    int32_t alignment;    /* default 4 */
    int32_t row_length;   /* default 0 */
    int32_t image_height; /* default 0 */
    int32_t skip_pixels;  /* default 0 */
    int32_t skip_rows;    /* default 0 */
    int32_t skip_images;  /* default 0 */
};

static inline void hwgl_pixel_store_init(struct hwgl_pixel_store *s) {
    s->alignment = 4;
    s->row_length = 0;
    s->image_height = 0;
    s->skip_pixels = 0;
    s->skip_rows = 0;
    s->skip_images = 0;
}

static inline void hwgl_pixel_store_set(struct hwgl_pixel_store *unpack,
                                        struct hwgl_pixel_store *pack,
                                        uint32_t pname, int32_t param) {
    switch (pname) {
        case 0x0CF1u: /* GL_UNPACK_ROW_LENGTH */   unpack->row_length = param; break;
        case 0x0CF2u: /* GL_UNPACK_SKIP_ROWS */    unpack->skip_rows = param; break;
        case 0x0CF3u: /* GL_UNPACK_SKIP_PIXELS */  unpack->skip_pixels = param; break;
        case 0x0CF5u: /* GL_UNPACK_ALIGNMENT */    unpack->alignment = param > 0 ? param : 1; break;
        case 0x806Du: /* GL_UNPACK_SKIP_IMAGES */  unpack->skip_images = param; break;
        case 0x806Eu: /* GL_UNPACK_IMAGE_HEIGHT */ unpack->image_height = param; break;
        case 0x0D02u: /* GL_PACK_ROW_LENGTH */     pack->row_length = param; break;
        case 0x0D03u: /* GL_PACK_SKIP_ROWS */      pack->skip_rows = param; break;
        case 0x0D04u: /* GL_PACK_SKIP_PIXELS */    pack->skip_pixels = param; break;
        case 0x0D05u: /* GL_PACK_ALIGNMENT */      pack->alignment = param > 0 ? param : 1; break;
        case 0x806Bu: /* GL_PACK_SKIP_IMAGES */    pack->skip_images = param; break;
        case 0x806Cu: /* GL_PACK_IMAGE_HEIGHT */   pack->image_height = param; break;
        default: break;
    }
}

static inline uint32_t hwgl_format_components(uint32_t format) {
    switch (format) {
        case 0x1900u: /* GL_COLOR_INDEX */
        case 0x1901u: /* GL_STENCIL_INDEX */
        case 0x1902u: /* GL_DEPTH_COMPONENT */
        case 0x1903u: /* GL_RED */
        case 0x1904u: /* GL_GREEN */
        case 0x1905u: /* GL_BLUE */
        case 0x1906u: /* GL_ALPHA */
        case 0x1909u: /* GL_LUMINANCE */
        case 0x8D94u: /* GL_RED_INTEGER */
        case 0x8D95u: /* GL_GREEN_INTEGER */
        case 0x8D96u: /* GL_BLUE_INTEGER */
        case 0x8D97u: /* GL_ALPHA_INTEGER */
        case 0x8D9Cu: /* GL_LUMINANCE_INTEGER_EXT */
            return 1u;
        case 0x190Au: /* GL_LUMINANCE_ALPHA */
        case 0x8227u: /* GL_RG */
        case 0x8228u: /* GL_RG_INTEGER */
        case 0x84F9u: /* GL_DEPTH_STENCIL */
        case 0x8D9Du: /* GL_LUMINANCE_ALPHA_INTEGER_EXT */
            return 2u;
        case 0x1907u: /* GL_RGB */
        case 0x80E0u: /* GL_BGR */
        case 0x8D98u: /* GL_RGB_INTEGER */
        case 0x8D9Au: /* GL_BGR_INTEGER */
            return 3u;
        case 0x1908u: /* GL_RGBA */
        case 0x80E1u: /* GL_BGRA */
        case 0x8000u: /* GL_ABGR_EXT */
        case 0x8D99u: /* GL_RGBA_INTEGER */
        case 0x8D9Bu: /* GL_BGRA_INTEGER */
            return 4u;
        default:
            return 4u;
    }
}

static inline uint32_t hwgl_pixel_bytes(uint32_t format, uint32_t type) {
    switch (type) {
        case 0x8032u: /* GL_UNSIGNED_BYTE_3_3_2 */
        case 0x8362u: /* GL_UNSIGNED_BYTE_2_3_3_REV */
            return 1u;
        case 0x8033u: /* GL_UNSIGNED_SHORT_4_4_4_4 */
        case 0x8365u: /* GL_UNSIGNED_SHORT_4_4_4_4_REV */
        case 0x8034u: /* GL_UNSIGNED_SHORT_5_5_5_1 */
        case 0x8366u: /* GL_UNSIGNED_SHORT_1_5_5_5_REV */
        case 0x8363u: /* GL_UNSIGNED_SHORT_5_6_5 */
        case 0x8364u: /* GL_UNSIGNED_SHORT_5_6_5_REV */
        case 0x8D61u: /* GL_HALF_FLOAT_OES */
            return 2u;
        case 0x8035u: /* GL_UNSIGNED_INT_8_8_8_8 */
        case 0x8367u: /* GL_UNSIGNED_INT_8_8_8_8_REV */
        case 0x8036u: /* GL_UNSIGNED_INT_10_10_10_2 */
        case 0x8368u: /* GL_UNSIGNED_INT_2_10_10_10_REV */
        case 0x84FAu: /* GL_UNSIGNED_INT_24_8 */
        case 0x8C3Bu: /* GL_UNSIGNED_INT_10F_11F_11F_REV */
        case 0x8C3Eu: /* GL_UNSIGNED_INT_5_9_9_9_REV */
            return 4u;
        case 0x8DADu: /* GL_FLOAT_32_UNSIGNED_INT_24_8_REV */
            return 8u;
        default:
            break;
    }
    uint32_t comps = hwgl_format_components(format);
    uint32_t elem_sz = 1u;
    switch (type) {
        case 0x1400u: /* GL_BYTE */
        case 0x1401u: /* GL_UNSIGNED_BYTE */
            elem_sz = 1u;
            break;
        case 0x1402u: /* GL_SHORT */
        case 0x1403u: /* GL_UNSIGNED_SHORT */
        case 0x140Bu: /* GL_HALF_FLOAT */
            elem_sz = 2u;
            break;
        case 0x1404u: /* GL_INT */
        case 0x1405u: /* GL_UNSIGNED_INT */
        case 0x1406u: /* GL_FLOAT */
            elem_sz = 4u;
            break;
        case 0x140Au: /* GL_DOUBLE */
        case 0x140Eu: /* GL_INT64_ARB */
        case 0x140Fu: /* GL_UNSIGNED_INT64_ARB */
            elem_sz = 8u;
            break;
        case 0x1A00u: /* GL_BITMAP */
            return 1u;
        default:
            elem_sz = 4u;
            break;
    }
    return comps * elem_sz;
}

static inline uint64_t hwgl_pixel_image_bytes(const struct hwgl_pixel_store *store,
                                              uint32_t dims,
                                              int32_t w, int32_t h, int32_t d,
                                              uint32_t format, uint32_t type) {
    if (w <= 0 || h <= 0 || d <= 0) return 0ull;
    struct hwgl_pixel_store def = {4, 0, 0, 0, 0, 0};
    const struct hwgl_pixel_store *s = store ? store : &def;

    uint64_t align = (uint64_t)(s->alignment > 0 ? s->alignment : 4);
    if (align != 1 && align != 2 && align != 4 && align != 8) align = 4;

    uint64_t row_pixels = s->row_length > 0 ? (uint64_t)s->row_length : (uint64_t)w;
    uint64_t img_rows = (dims == 3 && s->image_height > 0) ? (uint64_t)s->image_height : (uint64_t)h;
    uint64_t skip_px = s->skip_pixels > 0 ? (uint64_t)s->skip_pixels : 0ull;
    uint64_t skip_rows = (dims >= 2 && s->skip_rows > 0) ? (uint64_t)s->skip_rows : 0ull;
    uint64_t skip_imgs = (dims >= 3 && s->skip_images > 0) ? (uint64_t)s->skip_images : 0ull;

    if (type == 0x1A00u /* GL_BITMAP */) {
        uint64_t row_stride = (row_pixels + 7ull) / 8ull;
        row_stride = (row_stride + align - 1ull) & ~(align - 1ull);
        uint64_t last_row_bytes = (skip_px + (uint64_t)w + 7ull) / 8ull;
        return skip_imgs * img_rows * row_stride +
               skip_rows * row_stride +
               (uint64_t)(d - 1) * img_rows * row_stride +
               (uint64_t)(h - 1) * row_stride +
               last_row_bytes;
    }

    uint64_t px_bytes = (uint64_t)hwgl_pixel_bytes(format, type);
    uint64_t row_stride = row_pixels * px_bytes;
    row_stride = (row_stride + align - 1ull) & ~(align - 1ull);
    uint64_t last_row_bytes = (uint64_t)w * px_bytes;

    return skip_imgs * img_rows * row_stride +
           skip_rows * row_stride +
           skip_px * px_bytes +
           (uint64_t)(d - 1) * img_rows * row_stride +
           (uint64_t)(h - 1) * row_stride +
           last_row_bytes;
}

static inline uint32_t hwgl_gltype_bytes(uint32_t type) {
    switch (type) {
        case 0x1400u: /* GL_BYTE */
        case 0x1401u: /* GL_UNSIGNED_BYTE */
            return 1u;
        case 0x1402u: /* GL_SHORT */
        case 0x1403u: /* GL_UNSIGNED_SHORT */
        case 0x140Bu: /* GL_HALF_FLOAT */
            return 2u;
        case 0x1404u: /* GL_INT */
        case 0x1405u: /* GL_UNSIGNED_INT */
        case 0x1406u: /* GL_FLOAT */
        case 0x140Cu: /* GL_FIXED */
        case 0x8368u: /* GL_UNSIGNED_INT_2_10_10_10_REV */
        case 0x8C3Fu: /* GL_INT_2_10_10_10_REV */
        case 0x8C3Bu: /* GL_UNSIGNED_INT_10F_11F_11F_REV */
            return 4u;
        case 0x140Au: /* GL_DOUBLE */
        case 0x140Eu: /* GL_INT64_ARB */
        case 0x140Fu: /* GL_UNSIGNED_INT64_ARB */
            return 8u;
        default:
            return 4u;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* HYPERWIN_HW_GL_PIXEL_H */
