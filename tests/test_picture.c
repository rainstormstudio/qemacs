/*
 * Focused regression tests for display probing and QEPicture handling.
 */

#include "qe.h"

/* Minimal stubs for the parts of display.c not exercised here. */
struct QECharset charset_utf8;
QEColor const xterm_colors[256];

static int fail_malloc;
static int fail_mallocz;

void *qe_malloc_bytes(size_t size)
{
    if (fail_malloc)
        return NULL;
    return (malloc)(size);
}

void *qe_mallocz_bytes(size_t size)
{
    void *p;

    if (fail_mallocz)
        return NULL;
    p = (malloc)(size);
    if (p)
        memset(p, 0, size);
    return p;
}

static int failures;

#define CHECK(cond) do {                                                 \
        if (!(cond)) {                                                   \
            fprintf(stderr, "FAIL %s:%d: %s\n",                          \
                    __FILE__, __LINE__, #cond);                          \
            failures++;                                                  \
        }                                                                \
    } while (0)

static size_t expected_stride(int width, int bits)
{
    return ((((size_t)width * (size_t)bits) + 63) / 64) * 8;
}

static void test_picture_create(void)
{
    static const struct {
        QEBitmapFormat format;
        int bits;
    } formats[] = {
        { QEBITMAP_FORMAT_1BIT, 1 },
        { QEBITMAP_FORMAT_4BIT, 4 },
        { QEBITMAP_FORMAT_8BIT, 8 },
        { QEBITMAP_FORMAT_RGB565, 16 },
        { QEBITMAP_FORMAT_RGB555, 16 },
        { QEBITMAP_FORMAT_RGB24, 24 },
        { QEBITMAP_FORMAT_BGR24, 24 },
        { QEBITMAP_FORMAT_RGBA32, 32 },
        { QEBITMAP_FORMAT_BGRA32, 32 },
    };
    static const int widths[] = { 1, 2, 3, 7, 8, 9, 17, 31, 64 };
    size_t i, j;

    CHECK(qe_create_picture(0, 1, QEBITMAP_FORMAT_RGBA32, 0) == NULL);
    CHECK(qe_create_picture(1, 0, QEBITMAP_FORMAT_RGBA32, 0) == NULL);
    CHECK(qe_create_picture(-1, 1, QEBITMAP_FORMAT_RGBA32, 0) == NULL);
    CHECK(qe_create_picture(1, -1, QEBITMAP_FORMAT_RGBA32, 0) == NULL);
    CHECK(qe_create_picture(1, 1, QEBITMAP_FORMAT_YUV420P, 0) == NULL);
    CHECK(qe_create_picture(INT_MAX, INT_MAX,
                            QEBITMAP_FORMAT_RGBA32, 0) == NULL);

    fail_mallocz = 1;
    CHECK(qe_create_picture(4, 4, QEBITMAP_FORMAT_RGBA32, 0) == NULL);
    fail_mallocz = 0;

    fail_malloc = 1;
    CHECK(qe_create_picture(4, 4, QEBITMAP_FORMAT_RGBA32, 0) == NULL);
    fail_malloc = 0;

    for (i = 0; i < countof(formats); i++) {
        for (j = 0; j < countof(widths); j++) {
            int width = widths[j];
            int height = 3;
            size_t stride = expected_stride(width, formats[i].bits);
            QEPicture *pic = qe_create_picture(width, height,
                                               formats[i].format, 0);
            CHECK(pic != NULL);
            if (pic) {
                CHECK(pic->width == width);
                CHECK(pic->height == height);
                CHECK(pic->format == formats[i].format);
                CHECK(pic->linesize[0] == (int)stride);
                CHECK(pic->linesize[0] % 8 == 0);
                CHECK(pic->data[0] != NULL);
                if (pic->data[0])
                    pic->data[0][stride * height - 1] = 0x5A;
                qe_free_picture(&pic);
                CHECK(pic == NULL);
            }
        }
    }
}

static void fill_4bit_palette(QEColor palette[16])
{
    int i;

    for (i = 0; i < 16; i++)
        palette[i] = QERGB(i * 16, i * 8, i * 4);
}

static void test_picture_copy_4bit_odd(void)
{
    QEColor palette[16];
    QEPicture *src, *dst;
    int src_x, width, x;

    fill_4bit_palette(palette);
    src = qe_create_picture(8, 1, QEBITMAP_FORMAT_4BIT, 0);
    CHECK(src != NULL);
    if (!src)
        return;
    src->palette = palette;
    src->palette_size = 16;
    memset(src->data[0], 0, src->linesize[0]);
    for (x = 0; x < 8; x++) {
        int shift = (x & 1) ? 0 : 4;
        src->data[0][x >> 1] |= (unsigned char)(x << shift);
    }

    for (src_x = 0; src_x < 8; src_x++) {
        for (width = 1; src_x + width <= 8; width++) {
            dst = qe_create_picture(width, 1, QEBITMAP_FORMAT_RGBA32, 0);
            CHECK(dst != NULL);
            if (!dst)
                continue;
            CHECK(qe_picture_copy(dst, 0, 0, width, 1,
                                  src, src_x, 0, width, 1, 0) == 0);
            for (x = 0; x < width; x++)
                CHECK(((uint32_t *)(void *)dst->data[0])[x] ==
                      (uint32_t)palette[src_x + x]);
            qe_free_picture(&dst);
        }
    }

    /* Also exercise the conversion with scaling. */
    dst = qe_create_picture(3, 1, QEBITMAP_FORMAT_RGBA32, 0);
    CHECK(dst != NULL);
    if (dst) {
        CHECK(qe_picture_copy(dst, 0, 0, 3, 1,
                              src, 1, 0, 7, 1, 0) == 0);
        /* Nearest neighbor from 7 pixels to 3 samples 0, 3 and 6. */
        CHECK(((uint32_t *)(void *)dst->data[0])[0] ==
              (uint32_t)palette[1]);
        CHECK(((uint32_t *)(void *)dst->data[0])[1] ==
              (uint32_t)palette[4]);
        CHECK(((uint32_t *)(void *)dst->data[0])[2] ==
              (uint32_t)palette[7]);
        qe_free_picture(&dst);
    }
    src->palette = NULL;
    qe_free_picture(&src);
}

static void test_picture_scale_large(void)
{
    QEPicture *src, *dst;
    uint32_t *sp, *dp;
    int sw, dw, x;

    /* Downscale: (src_w - 1) * 0x10000 overflows int for src_w > 32768. */
    sw = 32769;
    dw = 2;
    src = qe_create_picture(sw, 1, QEBITMAP_FORMAT_RGBA32, 0);
    dst = qe_create_picture(dw, 1, QEBITMAP_FORMAT_RGBA32, 0);
    CHECK(src && dst);
    if (src && dst) {
        sp = (uint32_t *)(void *)src->data[0];
        dp = (uint32_t *)(void *)dst->data[0];
        for (x = 0; x < sw; x++)
            sp[x] = 0x10000000u + (uint32_t)x;
        CHECK(qe_picture_copy(dst, 0, 0, dw, 1,
                              src, 0, 0, sw, 1, 0) == 0);
        CHECK(dp[0] == sp[0]);
        CHECK(dp[1] == sp[sw - 1]);
    }
    qe_free_picture(&src);
    qe_free_picture(&dst);

    /* Upscale: src_w * 0x10000 overflows int for src_w > 32767. */
    sw = 32769;
    dw = 65538;
    src = qe_create_picture(sw, 1, QEBITMAP_FORMAT_RGBA32, 0);
    dst = qe_create_picture(dw, 1, QEBITMAP_FORMAT_RGBA32, 0);
    CHECK(src && dst);
    if (src && dst) {
        int64_t dx = ((int64_t)sw * 0x10000) / dw;
        int64_t sx0 = 0;

        sp = (uint32_t *)(void *)src->data[0];
        dp = (uint32_t *)(void *)dst->data[0];
        for (x = 0; x < sw; x++)
            sp[x] = 0x20000000u + (uint32_t)x;
        CHECK(qe_picture_copy(dst, 0, 0, dw, 1,
                              src, 0, 0, sw, 1, 0) == 0);
        CHECK(dp[0] == sp[0]);
        for (x = 0; x < dw; x++) {
            int idx = (int)((sx0 + (int64_t)x * dx) >> 16);
            CHECK(dp[x] == sp[idx]);
        }
    }
    qe_free_picture(&src);
    qe_free_picture(&dst);

    /* sx accumulation overflows int even when dimensions are close. */
    sw = 40000;
    dw = 40001;
    src = qe_create_picture(sw, 1, QEBITMAP_FORMAT_RGBA32, 0);
    dst = qe_create_picture(dw, 1, QEBITMAP_FORMAT_RGBA32, 0);
    CHECK(src && dst);
    if (src && dst) {
        int64_t dx = ((int64_t)sw * 0x10000) / dw;

        sp = (uint32_t *)(void *)src->data[0];
        dp = (uint32_t *)(void *)dst->data[0];
        for (x = 0; x < sw; x++)
            sp[x] = 0x30000000u + (uint32_t)x;
        CHECK(qe_picture_copy(dst, 0, 0, dw, 1,
                              src, 0, 0, sw, 1, 0) == 0);
        CHECK(dp[0] == sp[0]);
        for (x = dw - 256; x < dw; x++) {
            int idx = (int)(((int64_t)x * dx) >> 16);
            CHECK(dp[x] == sp[idx]);
        }
    }
    qe_free_picture(&src);
    qe_free_picture(&dst);

    /* sy accumulation overflow on tall pictures. */
    sw = 40000;
    dw = 40001;
    src = qe_create_picture(1, sw, QEBITMAP_FORMAT_RGBA32, 0);
    dst = qe_create_picture(1, dw, QEBITMAP_FORMAT_RGBA32, 0);
    CHECK(src && dst);
    if (src && dst) {
        int64_t dy = ((int64_t)sw * 0x10000) / dw;

        for (x = 0; x < sw; x++)
            *(uint32_t *)(void *)(src->data[0] +
                                  (size_t)x * src->linesize[0]) =
                0x40000000u + (uint32_t)x;
        CHECK(qe_picture_copy(dst, 0, 0, 1, dw,
                              src, 0, 0, 1, sw, 0) == 0);
        for (x = dw - 256; x < dw; x++) {
            int idx = (int)(((int64_t)x * dy) >> 16);
            uint32_t v = *(uint32_t *)(void *)(dst->data[0] +
                                               (size_t)x * dst->linesize[0]);
            CHECK(v == 0x40000000u + (uint32_t)idx);
        }
    }
    qe_free_picture(&src);
    qe_free_picture(&dst);
}

static QEDisplay dpy_zero;
static QEDisplay dpy_one;
static QEDisplay dpy_two;

static int probe_zero(void) { return 0; }
static int probe_one(void) { return 1; }
static int probe_two(void) { return 2; }

static void test_probe_display(void)
{
    unsetenv("QE_DISPLAY");
    display_driver = NULL;

    dpy_zero.name = "zero";
    dpy_zero.xfactor = dpy_zero.yfactor = 1;
    dpy_zero.dpy_probe = probe_zero;
    qe_register_display(NULL, &dpy_zero);

    dpy_one.name = "one";
    dpy_one.xfactor = dpy_one.yfactor = 1;
    dpy_one.dpy_probe = probe_one;
    qe_register_display(NULL, &dpy_one);

    dpy_two.name = "two";
    dpy_two.xfactor = dpy_two.yfactor = 1;
    dpy_two.dpy_probe = probe_two;
    qe_register_display(NULL, &dpy_two);

    /* Explicit selection is honored even when the probe returns 0. */
    display_driver = "zero";
    CHECK(probe_display() == &dpy_zero);

    /* Explicit selection ignores other drivers. */
    display_driver = "one";
    CHECK(probe_display() == &dpy_one);

    /* Automatic selection picks the highest probe. */
    display_driver = NULL;
    CHECK(probe_display() == &dpy_two);

    /* Failed initialization disables the driver probe. */
    dpy_two.dpy_probe = NULL;
    CHECK(probe_display() == &dpy_one);

    /* Explicit selection of a disabled driver must not loop forever. */
    display_driver = "two";
    CHECK(probe_display() == NULL);

    /* Disabled drivers are skipped by automatic fallback too. */
    display_driver = NULL;
    dpy_one.dpy_probe = NULL;
    CHECK(probe_display() == &dpy_zero);

    dpy_zero.dpy_probe = NULL;
    CHECK(probe_display() == NULL);
}

int main(void)
{
    test_probe_display();
    test_picture_create();
    test_picture_copy_4bit_odd();
    test_picture_scale_large();

    if (failures) {
        fprintf(stderr, "%d test(s) failed\n", failures);
        return 1;
    }
    printf("test_picture: all tests passed\n");
    return 0;
}
