#include "recomp_cpu.h"
#include "recomp_dispatch.h"
#include "recomp_log.h"
#include "win32_hle.h"

#include <stdlib.h>

#define ICACHE_BITS 16u
#define ICACHE_SIZE (1u << ICACHE_BITS)
#define ICACHE_MASK (ICACHE_SIZE - 1u)

typedef struct {
    uint32_t va;
    RecompFn fn;
} ICacheSlot;

static ICacheSlot g_icache[ICACHE_SIZE];

static RecompFn lookup_lifted_fn(uint32_t va) {
    uint32_t lo = 0;
    uint32_t hi = g_recomp_fn_count;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1);
        uint32_t mva = g_recomp_fn_table[mid].va;
        if (mva == va) {
            return g_recomp_fn_table[mid].fn;
        } else if (mva < va) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

void recomp_call_indirect(CpuState *cpu, uint32_t target_va) {
    /* Fast path: O(1) direct-mapped inline cache for lifted guest functions */
    if (__builtin_expect(target_va != 0u && target_va < 0xFE000000u, 1)) {
        uint32_t slot = (target_va ^ (target_va >> 16)) & ICACHE_MASK;
        if (__builtin_expect(g_icache[slot].va == target_va, 1)) {
            g_icache[slot].fn(cpu);
            return;
        }
        /* MSVC strstr() single-char fast-path tail-jumps directly into strchr+6 (0x00637c96) */
        if (target_va == 0x00637c96u) {
            uint32_t str_va = mem_r32(cpu, cpu->esp + 4u);
            uint8_t  ch     = (uint8_t)(cpu->eax & 0xFFu);
            uint32_t res    = 0;
            if (str_va && str_va < cpu->mem_size) {
                const char *s = (const char *)(cpu->mem + str_va);
                const char *p = strchr(s, (int)ch);
                if (p) res = str_va + (uint32_t)(p - s);
            }
            cpu->eax = res;
            cpu->eip = cpu_pop32(cpu);
            return;
        }
        RecompFn fn = lookup_lifted_fn(target_va);
        if (__builtin_expect(fn != NULL, 1)) {
            g_icache[slot].va = target_va;
            g_icache[slot].fn = fn;
            fn(cpu);
            return;
        }
    } else if (win32_hle_try_dispatch(cpu, target_va)) {
        return;
    }
    static uint32_t unres_count = 0;
    if (unres_count < 16) {
        LOG_WARN("recomp",
                 "Unresolved indirect call/jmp to 0x%08x from caller~0x%08x (ESP=0x%08x EAX=0x%08x ECX=0x%08x EDX=0x%08x)",
                 target_va, mem_r32(cpu, cpu->esp), cpu->esp, cpu->eax, cpu->ecx, cpu->edx);
        unres_count++;
    }
    /* Pop return address so caller doesn't immediately corrupt stack during bring-up */
    cpu->eip = cpu_pop32(cpu);
    cpu->eax = 0;
}

void recomp_unimplemented(CpuState *cpu, uint32_t va, const char *desc) {
    static uint32_t logged = 0;
    if (logged < 64) {
        LOG_WARN("recomp", "Unimplemented x86 at 0x%08x: %s (EAX=0x%08x ESP=0x%08x)",
                 va, desc, cpu->eax, cpu->esp);
        logged++;
    }
}
