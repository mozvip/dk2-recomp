#ifndef DK2_RECOMP_DISPATCH_H
#define DK2_RECOMP_DISPATCH_H

#include "recomp_cpu.h"

typedef struct RecompFnEntry {
    uint32_t va;
    RecompFn fn;
} RecompFnEntry;

typedef struct RecompIatEntry {
    uint32_t iat_va;
    const char *dll;
    const char *name;
    uint16_t ordinal;
} RecompIatEntry;

extern const RecompFnEntry g_recomp_fn_table[];
extern const uint32_t      g_recomp_fn_count;

extern const RecompIatEntry g_recomp_iat_table[];
extern const uint32_t       g_recomp_iat_count;

extern const uint32_t g_recomp_entry_va;
extern const uint32_t g_recomp_image_base;

#endif /* DK2_RECOMP_DISPATCH_H */
