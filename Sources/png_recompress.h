#ifndef PNG_RECOMPRESS_H
#define PNG_RECOMPRESS_H

#include <stddef.h>

/// Shrinks an 8-bit truecolour or grey+alpha PNG held in memory: blanks the invisible colour
/// under fully transparent pixels, then reduces the image to a palette of up to 256 colours.
/// If 256 colours would look bad it stays truecolour (lossless apart from the invisible pixels).
/// Keeps colour profile, EXIF, resolution and text chunks byte for byte; drops XMP and
/// Content Credentials (C2PA).
///
/// Returns 0 on success (*out is malloc'd, caller frees), 1 if this kind of PNG isn't handled
/// here (16-bit, interlaced, already palette-based, ...), -1 if the file is damaged (see err).
int png_recompress(const unsigned char *in, size_t in_len,
                   unsigned char **out, size_t *out_len,
                   char *err, size_t err_len);

#endif
