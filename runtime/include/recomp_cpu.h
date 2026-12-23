#ifndef DK2_RECOMP_CPU_H
#define DK2_RECOMP_CPU_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_log.h"

typedef struct CpuState {
    uint32_t eax, ecx, edx, ebx;
    uint32_t esp, ebp, esi, edi;
    uint32_t eip;

    /* Core EFLAGS bits (0 or 1) */
    uint32_t cf, zf, sf, of, pf, df;

    /* x87 FPU stack */
    double   st[8];
    int32_t  fpu_top;
    uint16_t fpu_sw;
    uint16_t fpu_cw;

    /* Flat 32-bit guest memory */
    uint8_t * __restrict__ mem;
    uint32_t mem_size;
    uint32_t fs_base; /* Win32 TEB linear address for FS:[...] accesses */
} CpuState;

typedef void (*RecompFn)(CpuState *cpu);

/* Flat memory read/write helpers */
static inline uint8_t mem_r8(const CpuState *c, uint32_t addr) {
    return __builtin_expect(addr < c->mem_size, 1) ? c->mem[addr] : 0;
}
static inline uint16_t mem_r16(const CpuState *c, uint32_t addr) {
    uint16_t v = 0;
    if (__builtin_expect(addr <= c->mem_size - 2u, 1)) memcpy(&v, c->mem + addr, 2);
    return v;
}
static inline uint32_t mem_r32(const CpuState *c, uint32_t addr) {
    uint32_t v = 0;
    if (__builtin_expect(addr <= c->mem_size - 4u, 1)) memcpy(&v, c->mem + addr, 4);
    return v;
}
static inline uint64_t mem_r64(const CpuState *c, uint32_t addr) {
    uint64_t v = 0;
    if (__builtin_expect(addr <= c->mem_size - 8u, 1)) memcpy(&v, c->mem + addr, 8);
    return v;
}
static inline float mem_rf32(const CpuState *c, uint32_t addr) {
    float v = 0.0f;
    if (__builtin_expect(addr <= c->mem_size - 4u, 1)) memcpy(&v, c->mem + addr, 4);
    return v;
}
static inline double mem_rf64(const CpuState *c, uint32_t addr) {
    double v = 0.0;
    if (__builtin_expect(addr <= c->mem_size - 8u, 1)) memcpy(&v, c->mem + addr, 8);
    return v;
}

static inline void mem_w8(CpuState *c, uint32_t addr, uint8_t v) {
    if (__builtin_expect(addr < c->mem_size, 1)) c->mem[addr] = v;
}
static inline void mem_w16(CpuState *c, uint32_t addr, uint16_t v) {
    if (__builtin_expect(addr <= c->mem_size - 2u, 1)) memcpy(c->mem + addr, &v, 2);
}
static inline void mem_w32(CpuState *c, uint32_t addr, uint32_t v) {
    if (__builtin_expect(addr <= c->mem_size - 4u, 1)) memcpy(c->mem + addr, &v, 4);
}
static inline void mem_w64(CpuState *c, uint32_t addr, uint64_t v) {
    if (__builtin_expect(addr <= c->mem_size - 8u, 1)) memcpy(c->mem + addr, &v, 8);
}
static inline void mem_wf32(CpuState *c, uint32_t addr, float v) {
    if (__builtin_expect(addr <= c->mem_size - 4u, 1)) memcpy(c->mem + addr, &v, 4);
}
static inline void mem_wf64(CpuState *c, uint32_t addr, double v) {
    if (__builtin_expect(addr <= c->mem_size - 8u, 1)) memcpy(c->mem + addr, &v, 8);
}

static inline void cpu_push32(CpuState *c, uint32_t v) {
    c->esp -= 4;
    mem_w32(c, c->esp, v);
}
static inline uint32_t cpu_pop32(CpuState *c) {
    uint32_t v = mem_r32(c, c->esp);
    c->esp += 4;
    return v;
}
static inline void cpu_push16(CpuState *c, uint16_t v) {
    c->esp -= 2;
    mem_w16(c, c->esp, v);
}
static inline uint16_t cpu_pop16(CpuState *c) {
    uint16_t v = mem_r16(c, c->esp);
    c->esp += 2;
    return v;
}

/* Sub-register helpers */
static inline uint8_t  r8_lo(uint32_t r) { return (uint8_t)(r & 0xFFu); }
static inline uint8_t  r8_hi(uint32_t r) { return (uint8_t)((r >> 8) & 0xFFu); }
static inline uint16_t r16(uint32_t r)   { return (uint16_t)(r & 0xFFFFu); }
static inline void w8_lo(uint32_t *r, uint8_t v)  { *r = (*r & 0xFFFFFF00u) | v; }
static inline void w8_hi(uint32_t *r, uint8_t v)  { *r = (*r & 0xFFFF00FFu) | ((uint32_t)v << 8); }
static inline void w16(uint32_t *r, uint16_t v)   { *r = (*r & 0xFFFF0000u) | v; }

/* Parity of low byte (1 = even number of set bits) */
static inline uint32_t calc_pf(uint8_t v) {
    return (uint32_t)(__builtin_parity((unsigned)v) ^ 1);
}

/* ALU flag setters */
static inline uint32_t alu_add32(CpuState *c, uint32_t a, uint32_t b, uint32_t cin) {
    uint64_t r64 = (uint64_t)a + (uint64_t)b + (uint64_t)cin;
    uint32_t r = (uint32_t)r64;
    c->cf = (r64 >> 32) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 31) & 1u;
    c->of = (((~(a ^ b)) & (a ^ r)) >> 31) & 1u;
    c->pf = calc_pf((uint8_t)r);
    return r;
}
static inline uint32_t alu_sub32(CpuState *c, uint32_t a, uint32_t b, uint32_t bin) {
    uint64_t r64 = (uint64_t)a - (uint64_t)b - (uint64_t)bin;
    uint32_t r = (uint32_t)r64;
    c->cf = (r64 >> 63) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 31) & 1u;
    c->of = (((a ^ b) & (a ^ r)) >> 31) & 1u;
    c->pf = calc_pf((uint8_t)r);
    return r;
}
static inline uint16_t alu_add16(CpuState *c, uint16_t a, uint16_t b, uint32_t cin) {
    uint32_t r32 = (uint32_t)a + (uint32_t)b + cin;
    uint16_t r = (uint16_t)r32;
    c->cf = (r32 >> 16) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 15) & 1u;
    c->of = (((~(a ^ b)) & (a ^ r)) >> 15) & 1u;
    c->pf = calc_pf((uint8_t)r);
    return r;
}
static inline uint16_t alu_sub16(CpuState *c, uint16_t a, uint16_t b, uint32_t bin) {
    uint32_t r32 = (uint32_t)a - (uint32_t)b - bin;
    uint16_t r = (uint16_t)r32;
    c->cf = (r32 >> 31) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 15) & 1u;
    c->of = (((a ^ b) & (a ^ r)) >> 15) & 1u;
    c->pf = calc_pf((uint8_t)r);
    return r;
}
static inline uint8_t alu_add8(CpuState *c, uint8_t a, uint8_t b, uint32_t cin) {
    uint32_t r32 = (uint32_t)a + (uint32_t)b + cin;
    uint8_t r = (uint8_t)r32;
    c->cf = (r32 >> 8) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 7) & 1u;
    c->of = (((~(a ^ b)) & (a ^ r)) >> 7) & 1u;
    c->pf = calc_pf(r);
    return r;
}
static inline uint8_t alu_sub8(CpuState *c, uint8_t a, uint8_t b, uint32_t bin) {
    uint32_t r32 = (uint32_t)a - (uint32_t)b - bin;
    uint8_t r = (uint8_t)r32;
    c->cf = (r32 >> 31) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 7) & 1u;
    c->of = (((a ^ b) & (a ^ r)) >> 7) & 1u;
    c->pf = calc_pf(r);
    return r;
}
static inline uint32_t alu_logic32(CpuState *c, uint32_t r) {
    c->cf = 0; c->of = 0;
    c->zf = (r == 0);
    c->sf = (r >> 31) & 1u;
    c->pf = calc_pf((uint8_t)r);
    return r;
}
static inline uint16_t alu_logic16(CpuState *c, uint16_t r) {
    c->cf = 0; c->of = 0;
    c->zf = (r == 0);
    c->sf = (r >> 15) & 1u;
    c->pf = calc_pf((uint8_t)r);
    return r;
}
static inline uint8_t alu_logic8(CpuState *c, uint8_t r) {
    c->cf = 0; c->of = 0;
    c->zf = (r == 0);
    c->sf = (r >> 7) & 1u;
    c->pf = calc_pf(r);
    return r;
}

/* No-parity-flag ALU helpers used when PF is dead (99.9%+ of instructions) */
static inline uint32_t alu_add32_nopf(CpuState *c, uint32_t a, uint32_t b, uint32_t cin) {
    uint64_t r64 = (uint64_t)a + (uint64_t)b + (uint64_t)cin;
    uint32_t r = (uint32_t)r64;
    c->cf = (r64 >> 32) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 31) & 1u;
    c->of = (((~(a ^ b)) & (a ^ r)) >> 31) & 1u;
    return r;
}
static inline uint32_t alu_sub32_nopf(CpuState *c, uint32_t a, uint32_t b, uint32_t bin) {
    uint64_t r64 = (uint64_t)a - (uint64_t)b - (uint64_t)bin;
    uint32_t r = (uint32_t)r64;
    c->cf = (r64 >> 63) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 31) & 1u;
    c->of = (((a ^ b) & (a ^ r)) >> 31) & 1u;
    return r;
}
static inline uint16_t alu_add16_nopf(CpuState *c, uint16_t a, uint16_t b, uint32_t cin) {
    uint32_t r32 = (uint32_t)a + (uint32_t)b + cin;
    uint16_t r = (uint16_t)r32;
    c->cf = (r32 >> 16) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 15) & 1u;
    c->of = (((~(a ^ b)) & (a ^ r)) >> 15) & 1u;
    return r;
}
static inline uint16_t alu_sub16_nopf(CpuState *c, uint16_t a, uint16_t b, uint32_t bin) {
    uint32_t r32 = (uint32_t)a - (uint32_t)b - bin;
    uint16_t r = (uint16_t)r32;
    c->cf = (r32 >> 31) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 15) & 1u;
    c->of = (((a ^ b) & (a ^ r)) >> 15) & 1u;
    return r;
}
static inline uint8_t alu_add8_nopf(CpuState *c, uint8_t a, uint8_t b, uint32_t cin) {
    uint32_t r32 = (uint32_t)a + (uint32_t)b + cin;
    uint8_t r = (uint8_t)r32;
    c->cf = (r32 >> 8) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 7) & 1u;
    c->of = (((~(a ^ b)) & (a ^ r)) >> 7) & 1u;
    return r;
}
static inline uint8_t alu_sub8_nopf(CpuState *c, uint8_t a, uint8_t b, uint32_t bin) {
    uint32_t r32 = (uint32_t)a - (uint32_t)b - bin;
    uint8_t r = (uint8_t)r32;
    c->cf = (r32 >> 31) & 1u;
    c->zf = (r == 0);
    c->sf = (r >> 7) & 1u;
    c->of = (((a ^ b) & (a ^ r)) >> 7) & 1u;
    return r;
}
static inline uint32_t alu_logic32_nopf(CpuState *c, uint32_t r) {
    c->cf = 0; c->of = 0;
    c->zf = (r == 0);
    c->sf = (r >> 31) & 1u;
    return r;
}
static inline uint16_t alu_logic16_nopf(CpuState *c, uint16_t r) {
    c->cf = 0; c->of = 0;
    c->zf = (r == 0);
    c->sf = (r >> 15) & 1u;
    return r;
}
static inline uint8_t alu_logic8_nopf(CpuState *c, uint8_t r) {
    c->cf = 0; c->of = 0;
    c->zf = (r == 0);
    c->sf = (r >> 7) & 1u;
    return r;
}

/* x87 FPU stack helpers */
static inline void fpu_push(CpuState *c, double v) {
    c->fpu_top = (c->fpu_top - 1) & 7;
    c->st[c->fpu_top] = v;
}
static inline double fpu_pop(CpuState *c) {
    double v = c->st[c->fpu_top];
    c->fpu_top = (c->fpu_top + 1) & 7;
    return v;
}
static inline double *fpu_st(CpuState *c, int i) {
    return &c->st[(c->fpu_top + i) & 7];
}
static inline void fpu_set_cmp(CpuState *c, double a, double b) {
    c->fpu_sw &= (uint16_t)~0x4500u;
    if (isnan(a) || isnan(b)) {
        c->fpu_sw |= 0x4500u;
    } else if (a < b) {
        c->fpu_sw |= 0x0100u;
    } else if (a == b) {
        c->fpu_sw |= 0x4000u;
    }
}
static inline double fpu_round(CpuState *c, double v) {
    switch ((c->fpu_cw >> 10) & 3u) {
        case 1u: return floor(v);
        case 2u: return ceil(v);
        case 3u: return trunc(v);
        default: return rint(v);
    }
}
static inline int64_t fpu_to_int(CpuState *c, double v) {
    switch ((c->fpu_cw >> 10) & 3u) {
        case 1u: return (int64_t)floor(v);
        case 2u: return (int64_t)ceil(v);
        case 3u: return (int64_t)trunc(v);
        default: return llrint(v);
    }
}

void recomp_call_indirect(CpuState *cpu, uint32_t target_va);
void recomp_unimplemented(CpuState *cpu, uint32_t va, const char *desc);
int32_t win32_cursor_ref_dim(int32_t sw, int32_t sh, bool is_height);
bool recomp_cfg_hor_plus_fov(void);
bool recomp_cfg_disable_border_scroll(void);
int32_t recomp_scale_key_pan_vel(int32_t vel);
uint32_t recomp_scale_key_pan_dt(uint32_t dt_ms);
void win32_play_movie(CpuState *cpu, uint32_t path_va);

#endif /* DK2_RECOMP_CPU_H */
