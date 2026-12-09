/* Images as Pi takes them (image.c): which bytes are a supported image,
 * the inline size limit, auto-resize/conversion orchestration over the codec
 * seam, and base64. No database and no I/O here, so tools, clients and
 * provider adapters share one set of rules. */
#ifndef PIC_IMAGE_H
#define PIC_IMAGE_H

#include <stddef.h>

/* Pi's DEFAULT_MAX_BYTES: 4.5MB of base64 payload, under the strictest provider's 5MB per image. */
#define PIC_IMAGE_MAX_BASE64 ((size_t)(4.5 * 1024 * 1024))
/* Pi's default auto-resize bounds and JPEG quality (image-resize-core.ts). */
#define PIC_IMAGE_RESIZE_MAX_DIM 2000
#define PIC_IMAGE_DEFAULT_JPEG_QUALITY 80

/* Pi's notes when an image cannot go inline (image-process.ts). */
#define PIC_IMAGE_TOO_BIG "[Image omitted: could not be resized below the inline image size limit.]"
#define PIC_IMAGE_UNCONVERTIBLE "[Image omitted: could not be converted to a supported inline image format.]"
/* Pi's notice when images.blockImages is enabled (sdk.ts). */
#define PIC_IMAGE_BLOCKED "Image reading is disabled."

/* Pi's placeholders for a model without image input (transform-messages.ts). */
#define PIC_IMAGE_USER_PLACEHOLDER "(image omitted: model does not support images)"
#define PIC_IMAGE_TOOL_PLACEHOLDER "(tool image omitted: model does not support images)"
/* An image whose bytes retention pruned (pic prune). */
#define PIC_IMAGE_REMOVED "[image removed]"

#define PIC_IMAGE_MAX_SIDE 8000 /* pixels: what the providers take at all (the strictest one's limit) */

/* An image to attach: its bytes and MIME type; width and height (pixels)
 * once checked. */
typedef struct {
    const char *mime;
    const unsigned char *data;
    size_t len;
    long width, height;
} pic_image;

/* Codec callbacks registered by the composition root (image_codec.c) so core
 * stays independent of the bundled image codec. All functions return 0 on
 * success and -1 on error (exif_orientation returns 1..8). */
typedef struct {
    int (*decode)(const unsigned char *data, size_t len, unsigned char **px, int *w, int *h);
    int (*exif_orientation)(const unsigned char *data, size_t len);
    int (*scale)(const unsigned char *src_px, int src_w, int src_h, int dst_w, int dst_h, unsigned char **dst_px);
    int (*encode_png)(const unsigned char *px, int w, int h, unsigned char **out, size_t *out_len);
    int (*encode_jpeg)(const unsigned char *px, int w, int h, int quality, unsigned char **out, size_t *out_len);
} pic_image_codec_ops;

void pic_image_codec_register(const pic_image_codec_ops *ops);

enum {
    PIC_IMAGE_OK,
    PIC_IMAGE_INVALID,     /* not an image, or its header is broken */
    PIC_IMAGE_MISMATCH,    /* the declared type is not what the data is */
    PIC_IMAGE_UNSUPPORTED, /* a format that could not be converted to an inline type */
    PIC_IMAGE_TOO_LARGE,   /* over provider pixel/byte limits and could not be resized */
};

/* Result of pic_image_process: OWNED is non-NULL when DATA was newly allocated
 * (converted or resized) and must be freed with pic_image_result_free. HINT
 * holds any conversion and/or dimension note (empty string when none). */
typedef struct {
    const char *mime;
    unsigned char *owned;
    const unsigned char *data;
    size_t len;
    long width, height;
    long orig_width, orig_height;
    int was_resized;
    char hint[256];
} pic_image_result;

void pic_image_result_free(pic_image_result *r);

/* Reads IMG's header without decoding it: PNG (IHDR and its CRC), JPEG
 * (the first frame header), GIF (the logical screen), WebP (VP8, VP8L or
 * VP8X). On PIC_IMAGE_OK mime is the sniffed type and width and height are
 * set. DECLARED, when not NULL, is a type the sender claimed, which must be
 * the sniffed one. Else why (when not NULL) says what is wrong. */
int pic_image_inspect(pic_image *img, const char *declared, char *why, size_t cap);
/* Makes an inspected IMG fit what providers take without decoding:
 * PIC_IMAGE_TOO_LARGE past 8000 px a side or the 4.5MB base64 limit. */
int pic_image_fit(pic_image *img, char *why, size_t cap);
/* pic_image_inspect, then pic_image_fit. */
int pic_image_check(pic_image *img, const char *declared, char *why, size_t cap);
/* Pi's processImage: inspects DATA, converts BMP to PNG, and when AUTO_RESIZE
 * is non-zero scales oversized images (or re-orients JPEG/WebP with EXIF
 * orientation > 1) to fit 2000x2000 and < 4.5MB base64. */
int pic_image_process(const unsigned char *data, size_t len, const char *declared, int auto_resize,
                      pic_image_result *out, char *why, size_t cap);
/* Decodes DATA through the registered codec (applying EXIF orientation),
 * downscales proportionally to fit MAX_W x MAX_H when both are > 0 and the
 * decoded image exceeds them, and encodes an 8-bit PNG into *OUT (*OUT_LEN
 * bytes); W and H receive the pre-scale decoded dimensions when non-NULL.
 * Returns 0 on success, -1 without a codec or on decode/scale/encode failure.
 * Caller frees *OUT. */
int pic_image_to_png_fit(const unsigned char *data, size_t len, int max_w, int max_h, unsigned char **out,
                         size_t *out_len, int *w, int *h);
/* Same as pic_image_to_png_fit without downscaling. */
int pic_image_to_png(const unsigned char *data, size_t len, unsigned char **out, size_t *out_len, int *w, int *h);
/* Pi's note for an image that cannot go inline (the read tool's). */
const char *pic_image_note(int rc);

/* Policy and owned-buffer tracking for pic_image_prepare_ex. */
typedef struct {
    int auto_resize;
    int block_images;
    unsigned char **owned;
    size_t nowned;
} pic_image_prep;

void pic_image_prep_free(pic_image_prep *p);

/* Pi's _normalizePromptImages for a message with auto_resize and block_images:
 * checks, converts and optionally resizes IMAGES[0..*N), appending conversion
 * or dimension hints (or the blocked notice) to the returned malloc'd text.
 * Any newly allocated image buffers are tracked in P; caller frees them with
 * pic_image_prep_free(P) after journaling the images. */
char *pic_image_prepare_ex(const char *text, pic_image *images, size_t *n, pic_image_prep *p, char *err,
                           size_t errcap);

/* Pi's detectSupportedImageMimeType: image/jpeg, png (not animated), gif,
 * webp or bmp from the leading bytes, else NULL. */
const char *pic_image_sniff(const unsigned char *b, size_t n);

/* Pi's normalizeSupportedImageMimeType: the inline type a declared MIME type
 * names (image/png, image/jpeg, image/gif, image/webp), else NULL. */
const char *pic_image_inline_mime(const char *declared);

/* Standard base64 of N bytes into out (4 * ((n + 2) / 3) + 1 bytes, NUL
 * terminated); the length written. */
size_t pic_base64_encode(const unsigned char *in, size_t n, char *out);
/* Decodes standard or URL-safe base64 (padding optional, whitespace
 * skipped) into out (at least 3 * (n / 4) + 3 bytes). The length, or
 * (size_t)-1 when the text is not base64. */
size_t pic_base64_decode(const char *in, size_t n, unsigned char *out);

#endif
