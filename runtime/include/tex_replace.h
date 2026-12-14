#ifndef DK2_TEX_REPLACE_H
#define DK2_TEX_REPLACE_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct TexReplaceStats {
    uint32_t indexed_files;
    uint32_t indexed_normals;
    uint32_t loaded_cache;
    uint32_t loaded_normals;
    uint32_t replaced_uploads;
    uint32_t dumped_textures;
} TexReplaceStats;

/* Initialize texture replacement subsystem (scans <tex_dir>/replace/ for <16-hex-hash>*.png).
 * Base directory defaults to "./textures" or $DK2_TEX_DIR if set. */
void tex_replace_init(void);

/* Clear cached replacement PNGs and rescan <tex_dir>/replace/. */
void tex_replace_reload(void);

/* Free all cached replacement buffers at shutdown. */
void tex_replace_shutdown(void);

/* Process a decoded RGBA8888 texture right before GPU upload:
 * - If g_recomp_cfg.dump_textures is enabled, dumps unique textures to <tex_dir>/dump/<hash>_<w>x<h>.png.
 * - If g_recomp_cfg.replace_textures is enabled and a matching PNG exists in <tex_dir>/replace/,
 *   returns true and sets (*out_w, *out_h, *out_rgba) to the cached replacement buffer (do not free/mutate).
 * - Otherwise returns false and sets (*out_w, *out_h, *out_rgba) to the original (w, h, rgba). */
bool tex_replace_process(uint32_t w, uint32_t h, const uint32_t *rgba,
                         uint32_t *out_w, uint32_t *out_h, const uint32_t **out_rgba);

/* Extended version that also returns an optional companion Normal+Roughness map (<hash>_nrm.png).
 * Sets (*out_nrm_rgba) to NULL if no companion normal map exists for this texture. */
bool tex_replace_process_ex(uint32_t w, uint32_t h, const uint32_t *rgba,
                            uint32_t *out_w, uint32_t *out_h, const uint32_t **out_rgba,
                            uint32_t *out_nrm_w, uint32_t *out_nrm_h, const uint32_t **out_nrm_rgba);

/* Query current base directory and live statistics for the F10 overlay. */
const char *tex_replace_get_dir(void);
void tex_replace_get_stats(TexReplaceStats *out);

#ifdef __cplusplus
}
#endif

#endif /* DK2_TEX_REPLACE_H */
