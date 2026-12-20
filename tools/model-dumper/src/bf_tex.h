#ifndef DK2_MODEL_DUMPER_BF_TEX_H
#define DK2_MODEL_DUMPER_BF_TEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Decode a Bullfrog EngineTextures.dat compressed payload (starting right after
 * the 12-byte width/height/size header) into RGBA8888 little-endian pixels
 * (byte order R, G, B, A).
 *
 * Returns true on success. If out_has_alpha is non-NULL, sets it to true when
 * the codec payload carries an alpha plane (flags & 0x80) or colorkey mask. */
bool bf_tex_decode_rgba(const uint8_t *src, size_t src_len,
                        uint32_t width, uint32_t height,
                        uint32_t *out_rgba, bool *out_has_alpha);

#endif /* DK2_MODEL_DUMPER_BF_TEX_H */
