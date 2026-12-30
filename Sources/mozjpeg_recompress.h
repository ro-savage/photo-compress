#ifndef MOZJPEG_RECOMPRESS_H
#define MOZJPEG_RECOMPRESS_H
#include <stddef.h>
#include <stdint.h>

/// Re-encodes a JPEG with mozjpeg at the given quality (0–100).
/// Keeps the EXIF block (date, camera, GPS, orientation) and ICC colour profile
/// byte-for-byte; drops XMP and MPF (which carry the HDR gain map).
/// Returns 0 on success; *out must be released with free().
/// On failure returns non-zero and writes a message into err.
int mozjpeg_recompress(const uint8_t *in, size_t in_len, int quality,
                       uint8_t **out, size_t *out_len,
                       char *err, size_t err_len);

#endif
