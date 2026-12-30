#include "mozjpeg_recompress.h"
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "jpeglib.h"

// libjpeg's default error handler calls exit(); this one jumps back instead.
struct err_mgr {
    struct jpeg_error_mgr pub;
    jmp_buf jump;
    char message[JMSG_LENGTH_MAX];
};

static void on_error(j_common_ptr cinfo) {
    struct err_mgr *e = (struct err_mgr *)cinfo->err;
    (*cinfo->err->format_message)(cinfo, e->message);
    longjmp(e->jump, 1);
}
static void on_message(j_common_ptr cinfo) { (void)cinfo; }  // silence warnings

static int starts_with(const jpeg_saved_marker_ptr m, const char *prefix, size_t n) {
    return m->data_length >= n && memcmp(m->data, prefix, n) == 0;
}

int mozjpeg_recompress(const uint8_t *in, size_t in_len, int quality,
                       uint8_t **out, size_t *out_len,
                       char *err, size_t err_len) {
    struct jpeg_decompress_struct d;
    struct jpeg_compress_struct c;
    struct err_mgr e;
    unsigned char *volatile buf = NULL;
    unsigned long volatile buf_len = 0;
    JSAMPARRAY volatile rows = NULL;
    volatile int c_created = 0;
    *out = NULL; *out_len = 0;

    // One error manager shared by decoder and encoder.
    d.err = c.err = jpeg_std_error(&e.pub);
    e.pub.error_exit = on_error;
    e.pub.output_message = on_message;
    e.message[0] = 0;

    if (setjmp(e.jump)) {
        snprintf(err, err_len, "%s", e.message);
        if (c_created) jpeg_destroy_compress(&c);
        jpeg_destroy_decompress(&d);
        free(buf);
        return 1;
    }

    // --- Decode -----------------------------------------------------------
    jpeg_create_decompress(&d);
    jpeg_save_markers(&d, JPEG_APP0 + 1, 0xFFFF);  // EXIF (and XMP, skipped later)
    jpeg_save_markers(&d, JPEG_APP0 + 2, 0xFFFF);  // ICC (and MPF, skipped later)
    jpeg_mem_src(&d, in, (unsigned long)in_len);
    jpeg_read_header(&d, TRUE);

    J_COLOR_SPACE space;
    if (d.jpeg_color_space == JCS_YCbCr && d.num_components == 3) space = JCS_YCbCr;
    else if (d.jpeg_color_space == JCS_GRAYSCALE && d.num_components == 1) space = JCS_GRAYSCALE;
    else {
        snprintf(err, err_len, "unsupported JPEG colour space (CMYK?)");
        jpeg_destroy_decompress(&d);
        return 2;
    }
    d.out_color_space = space;  // stay in YCbCr: no RGB round-trip loss
    jpeg_start_decompress(&d);

    // --- Encode -----------------------------------------------------------
    jpeg_create_compress(&c);
    c_created = 1;
    jpeg_mem_dest(&c, (unsigned char **)&buf, (unsigned long *)&buf_len);
    c.image_width = d.output_width;
    c.image_height = d.output_height;
    c.input_components = d.output_components;
    c.in_color_space = space;
    jpeg_set_defaults(&c);  // mozjpeg defaults: progressive, trellis, optimised scans
    jpeg_set_quality(&c, quality, TRUE);
    jpeg_start_compress(&c, TRUE);

    for (jpeg_saved_marker_ptr m = d.marker_list; m; m = m->next) {
        if ((m->marker == JPEG_APP0 + 1 && starts_with(m, "Exif\0\0", 6)) ||
            (m->marker == JPEG_APP0 + 2 && starts_with(m, "ICC_PROFILE\0", 12))) {
            jpeg_write_marker(&c, m->marker, m->data, m->data_length);
        }
    }

    size_t row_stride = (size_t)d.output_width * d.output_components;
    rows = (*d.mem->alloc_sarray)((j_common_ptr)&d, JPOOL_IMAGE, (JDIMENSION)row_stride, 16);
    while (d.output_scanline < d.output_height) {
        JDIMENSION n = jpeg_read_scanlines(&d, rows, 16);
        jpeg_write_scanlines(&c, rows, n);
    }

    jpeg_finish_compress(&c);
    jpeg_finish_decompress(&d);

    // Truncated or corrupt input only raises warnings in libjpeg (it fills the gap
    // with grey). Never replace a photo with a damaged copy: refuse instead.
    if (e.pub.num_warnings > 0) {
        snprintf(err, err_len, "file looks damaged or incomplete");
        jpeg_destroy_compress(&c);
        jpeg_destroy_decompress(&d);
        free(buf);
        return 3;
    }
    jpeg_destroy_compress(&c);
    jpeg_destroy_decompress(&d);

    *out = buf;
    *out_len = buf_len;
    return 0;
}
