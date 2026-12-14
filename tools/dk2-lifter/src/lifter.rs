use std::collections::{BTreeMap, BTreeSet, HashSet};
use std::fmt::Write as _;

use iced_x86::{
    Decoder, DecoderOptions, FastFormatter, FlowControl, Instruction, Mnemonic, OpKind, Register,
};

use crate::discover::DiscoveredFunction;
use crate::pe::PeImage;

#[derive(Default)]
pub struct LiftStats {
    pub functions: usize,
    pub total_instrs: usize,
    pub lifted_instrs: usize,
    pub unimplemented_instrs: usize,
}

pub fn lift_function(
    pe: &PeImage,
    func: DiscoveredFunction,
    known_funcs: &HashSet<u32>,
    stats: &mut LiftStats,
) -> String {
    stats.functions += 1;
    // Native C overrides for MSVC CRT x87 intrinsics that rely on raw FPU exception/fnsave state
    if func.start_va == 0x0063_6520 {
        // MSVC `_CIpow`: ST(0)=exp, ST(1)=base -> pops both, pushes pow(base, exp)
        return concat!(
            "void sub_00636520(CpuState *c) {\n",
            "    double __exp = fpu_pop(c);\n",
            "    double __base = fpu_pop(c);\n",
            "    fpu_push(c, pow(__base, __exp));\n",
            "    c->eip = cpu_pop32(c);\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0044_9a30 {
        // CCamera::setModeConfig (thiscall, 1 arg): scale max zoom-out distance via DK2_MAX_ZOOM (default 2.0x)
        // and register the active CCamera* for modern mouse camera rotation.
        return concat!(
            "extern void win32_input_register_camera(uint32_t cam_va);\n",
            "void sub_00449a30(CpuState *c) {\n",
            "    uint32_t __src = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __this = c->ecx;\n",
            "    win32_input_register_camera(__this);\n",
            "    uint8_t __mode = mem_r8(c, __src + 0x96u);\n",
            "    if (__mode > 0 && __mode < 0x13u) {\n",
            "        uint32_t __dst = __this + 0x28u + (uint32_t)__mode * 0x98u;\n",
            "        if ((uint64_t)__src + 0x98u <= c->mem_size && (uint64_t)__dst + 0x98u <= c->mem_size) {\n",
            "            memcpy(c->mem + __dst, c->mem + __src, 0x98u);\n",
            "            int32_t __min_z = (int32_t)mem_r32(c, __dst + 0x78u);\n",
            "            int32_t __max_z = (int32_t)mem_r32(c, __dst + 0x7cu);\n",
            "            static double __zoom_scale = -1.0;\n",
            "            if (__zoom_scale < 0.0) {\n",
            "                const char *__env = getenv(\"DK2_MAX_ZOOM\");\n",
            "                __zoom_scale = (__env && __env[0]) ? atof(__env) : 2.0;\n",
            "                if (__zoom_scale < 1.0) __zoom_scale = 1.0;\n",
            "                if (__zoom_scale > 5.0) __zoom_scale = 5.0;\n",
            "            }\n",
            "            if (__max_z > __min_z && __zoom_scale > 1.0) {\n",
            "                int32_t __new_max = (int32_t)((double)__max_z * __zoom_scale);\n",
            "                mem_w32(c, __dst + 0x7cu, (uint32_t)__new_max);\n",
            "                fprintf(stderr, \"[recomp-cam] mode=%u zoom=[%d..%d] -> max=%d (x%.2f, spec=%u)\\n\",\n",
            "                        (unsigned)__mode, __min_z, __max_z, __new_max, __zoom_scale,\n",
            "                        mem_r32(c, 0x00759aecu));\n",
            "            }\n",
            "        }\n",
            "    }\n",
            "    c->eip = cpu_pop32(c); c->esp += 4u; return;\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0052_c560 {
        // CWindowManager::mouseScreenToVirtual(Point *out) — centered 4:3 HUD in widescreen/ultrawide
        return concat!(
            "void sub_0052c560(CpuState *c) {\n",
            "    uint32_t __this = c->ecx;\n",
            "    uint32_t __out = mem_r32(c, c->esp + 4u);\n",
            "    int32_t __mx = (int32_t)mem_r32(c, __this + 0xacu);\n",
            "    int32_t __my = (int32_t)mem_r32(c, __this + 0xb0u);\n",
            "    int32_t __sw = (int32_t)mem_r32(c, __this + 0x04u);\n",
            "    int32_t __sh = (int32_t)mem_r32(c, __this + 0x08u);\n",
            "    int32_t __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw;\n",
            "    int32_t __hx = (__sw - __hw) / 2;\n",
            "    int32_t __vx = (__hw > 0) ? (int32_t)((int64_t)(__mx - __hx) * 2560 / __hw) : 0;\n",
            "    int32_t __vy = (__sh > 0) ? (int32_t)((int64_t)__my * 1920 / __sh) : 0;\n",
            "    mem_w32(c, __out, (uint32_t)__vx);\n",
            "    mem_w32(c, __out + 4u, (uint32_t)__vy);\n",
            "    c->eax = __out;\n",
            "    c->eip = cpu_pop32(c); c->esp += 4u; return;\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0052_c5a0 {
        // CWindowManager::virtualToScreenPointOrSize(Point *out, const Point *in)
        // Scales X by 4:3 hud_w/2560 (unstretched). Adds hud_x0 only for known screen-position callers.
        return concat!(
            "void sub_0052c5a0(CpuState *c) {\n",
            "    uint32_t __this = c->ecx;\n",
            "    uint32_t __ret = mem_r32(c, c->esp);\n",
            "    uint32_t __out = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __in  = mem_r32(c, c->esp + 8u);\n",
            "    int32_t __vx = (int32_t)mem_r32(c, __in);\n",
            "    int32_t __vy = (int32_t)mem_r32(c, __in + 4u);\n",
            "    int32_t __sw = (int32_t)mem_r32(c, __this + 0x04u);\n",
            "    int32_t __sh = (int32_t)mem_r32(c, __this + 0x08u);\n",
            "    int32_t __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw;\n",
            "    int32_t __hx = (__sw - __hw) / 2;\n",
            "    int32_t __sx = (int32_t)((int64_t)__vx * __hw / 2560);\n",
            "    int32_t __sy = (int32_t)((int64_t)__vy * __sh / 1920);\n",
            "    /* Add hud_x0 for screen-position callers (minimap, top/bottom HUD, tooltips, etc.) */\n",
            "    if ((__ret >= 0x0041b180u && __ret < 0x0041c000u) ||\n",
            "        (__ret >= 0x0041edc0u && __ret < 0x0041ef50u) ||\n",
            "        (__ret >= 0x0041f480u && __ret < 0x0041f650u) ||\n",
            "        __ret == 0x0041c780u || __ret == 0x00422598u || __ret == 0x004190c0u ||\n",
            "        __ret == 0x0041a085u || __ret == 0x0041a0cfu ||\n",
            "        __ret == 0x0042867eu || __ret == 0x0042a6ddu || __ret == 0x0042adc5u ||\n",
            "        __ret == 0x00420dfcu || __ret == 0x00420e2du || __ret == 0x00420e67u ||\n",
            "        __ret == 0x00420e9du || __ret == 0x00420eceu || __ret == 0x00420effu ||\n",
            "        __ret == 0x0041431cu || __ret == 0x004168beu) {\n",
            "        __sx += __hx;\n",
            "    }\n",
            "    mem_w32(c, __out, (uint32_t)__sx);\n",
            "    mem_w32(c, __out + 4u, (uint32_t)__sy);\n",
            "    c->eax = __out;\n",
            "    c->eip = cpu_pop32(c); c->esp += 8u; return;\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0052_c5f0 {
        // CWindowManager::screenToVirtualPoint(Point *out, const Point *in)
        return concat!(
            "void sub_0052c5f0(CpuState *c) {\n",
            "    uint32_t __this = c->ecx;\n",
            "    uint32_t __out = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __in  = mem_r32(c, c->esp + 8u);\n",
            "    int32_t __sx = (int32_t)mem_r32(c, __in);\n",
            "    int32_t __sy = (int32_t)mem_r32(c, __in + 4u);\n",
            "    int32_t __sw = (int32_t)mem_r32(c, __this + 0x04u);\n",
            "    int32_t __sh = (int32_t)mem_r32(c, __this + 0x08u);\n",
            "    int32_t __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw;\n",
            "    int32_t __hx = (__sw - __hw) / 2;\n",
            "    int32_t __vx = (__hw > 0) ? (int32_t)((int64_t)(__sx - __hx) * 2560 / __hw) : 0;\n",
            "    int32_t __vy = (__sh > 0) ? (int32_t)((int64_t)__sy * 1920 / __sh) : 0;\n",
            "    mem_w32(c, __out, (uint32_t)__vx);\n",
            "    mem_w32(c, __out + 4u, (uint32_t)__vy);\n",
            "    c->eax = __out;\n",
            "    c->eip = cpu_pop32(c); c->esp += 8u; return;\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0053_bcd0 {
        // CFrontEndComponent::playMovie(const char *path) — native FFmpeg + SDL2 EA TQI/TGQ player
        return concat!(
            "void sub_0053bcd0(CpuState *c) {\n",
            "    uint32_t __this = c->ecx;\n",
            "    uint32_t __path = mem_r32(c, c->esp + 4u);\n",
            "    if (mem_r32(c, 0x00756ef8u) == 0u && mem_r32(c, 0x0075b170u) != 0u) {\n",
            "        win32_play_movie(c, __path);\n",
            "        cpu_push32(c, 0x0053bfb9u); sub_005b5e90(c);\n",
            "        mem_w32(c, __this + 0x00000467u, c->eax);\n",
            "    }\n",
            "    c->eip = cpu_pop32(c); c->esp += 4u; return;\n",
            "}\n",
        )
        .to_string();
    }
    if func.start_va == 0x0061_8be0 {
        // CAudioStreamMgr::stopStream(uint32_t idx) — bounds-check against new[12] count header
        // (sub_006171b0 loops up to QMixer channel count > 12, reading OOB into adjacent heap).
        return concat!(
            "void sub_00618be0(CpuState *c) {\n",
            "    uint32_t __idx = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __arr = mem_r32(c, c->ecx);\n",
            "    uint32_t __cnt = (__arr >= 4u) ? mem_r32(c, __arr - 4u) : 0u;\n",
            "    if (!__arr || __idx >= __cnt) {\n",
            "        c->eip = cpu_pop32(c); c->esp += 4u; return;\n",
            "    }\n",
            "    c->ecx = __arr + __idx * 152u;\n",
            "    cpu_push32(c, 0x00618bf4u); sub_00619660(c);\n",
            "    c->eip = cpu_pop32(c); c->esp += 4u; return;\n",
            "}\n",
        )
        .to_string();
    }
    if func.start_va == 0x0061_8c00 {
        // CAudioStreamMgr::isStreamActive(uint32_t idx) — bounds-check against new[12] count header
        return concat!(
            "void sub_00618c00(CpuState *c) {\n",
            "    uint32_t __idx = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __arr = mem_r32(c, c->ecx);\n",
            "    uint32_t __cnt = (__arr >= 4u) ? mem_r32(c, __arr - 4u) : 0u;\n",
            "    if (!__arr || __idx >= __cnt) {\n",
            "        c->eax = 0u;\n",
            "        c->eip = cpu_pop32(c); c->esp += 4u; return;\n",
            "    }\n",
            "    c->ecx = __arr + __idx * 152u;\n",
            "    cpu_push32(c, 0x00618c14u); sub_006192f0(c);\n",
            "    c->eip = cpu_pop32(c); c->esp += 4u; return;\n",
            "}\n",
        )
        .to_string();
    }
    if func.start_va == 0x0061_8c90 {
        // CAudioStreamMgr::getStream(uint32_t idx) — bounds-check against new[12] count header
        return concat!(
            "void sub_00618c90(CpuState *c) {\n",
            "    uint32_t __idx = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __arr = mem_r32(c, c->ecx);\n",
            "    uint32_t __cnt = (__arr >= 4u) ? mem_r32(c, __arr - 4u) : 0u;\n",
            "    if (!__arr || __idx >= __cnt) {\n",
            "        c->eax = 0u;\n",
            "        c->eip = cpu_pop32(c); c->esp += 4u; return;\n",
            "    }\n",
            "    c->eax = __arr + __idx * 152u;\n",
            "    c->eip = cpu_pop32(c); c->esp += 4u; return;\n",
            "}\n",
        )
        .to_string();
    }
    if func.start_va == 0x0052_c630 {
        // CWindowManager::virtualToScreenRect(Rect *out, const Rect *in) — centered 4:3 HUD
        // Keep full widescreen width for the 3D world viewport callers (0x00405e49, 0x00405ea1, 0x004171fb).
        // Keep origin-relative 4:3 scaling (no hud_x0) for tooltip local measurement rect (0x0042e6f8).
        return concat!(
            "void sub_0052c630(CpuState *c) {\n",
            "    uint32_t __this = c->ecx;\n",
            "    uint32_t __ret = mem_r32(c, c->esp);\n",
            "    uint32_t __out = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __in  = mem_r32(c, c->esp + 8u);\n",
            "    int32_t __x0 = (int32_t)mem_r32(c, __in);\n",
            "    int32_t __y0 = (int32_t)mem_r32(c, __in + 4u);\n",
            "    int32_t __x1 = (int32_t)mem_r32(c, __in + 8u);\n",
            "    int32_t __y1 = (int32_t)mem_r32(c, __in + 12u);\n",
            "    int32_t __sw = (int32_t)mem_r32(c, __this + 0x04u);\n",
            "    int32_t __sh = (int32_t)mem_r32(c, __this + 0x08u);\n",
            "    if (__ret == 0x00405e49u || __ret == 0x00405ea1u || __ret == 0x004171fbu) {\n",
            "        int32_t __sy1 = (__sw * 3 > __sh * 4) ? __sh : (int32_t)((int64_t)__y1 * __sh / 1920);\n",
            "        mem_w32(c, __out,      (uint32_t)((int32_t)((int64_t)__x0 * __sw / 2560)));\n",
            "        mem_w32(c, __out + 4u, (uint32_t)((int32_t)((int64_t)__y0 * __sh / 1920)));\n",
            "        mem_w32(c, __out + 8u, (uint32_t)((int32_t)((int64_t)__x1 * __sw / 2560)));\n",
            "        mem_w32(c, __out + 12u,(uint32_t)__sy1);\n",
            "    } else if (__ret == 0x0042e6f8u) {\n",
            "        int32_t __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw;\n",
            "        mem_w32(c, __out,      (uint32_t)((int32_t)((int64_t)__x0 * __hw / 2560)));\n",
            "        mem_w32(c, __out + 4u, (uint32_t)((int32_t)((int64_t)__y0 * __sh / 1920)));\n",
            "        mem_w32(c, __out + 8u, (uint32_t)((int32_t)((int64_t)__x1 * __hw / 2560)));\n",
            "        mem_w32(c, __out + 12u,(uint32_t)((int32_t)((int64_t)__y1 * __sh / 1920)));\n",
            "    } else {\n",
            "        int32_t __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw;\n",
            "        int32_t __hx = (__sw - __hw) / 2;\n",
            "        mem_w32(c, __out,      (uint32_t)(__hx + (int32_t)((int64_t)__x0 * __hw / 2560)));\n",
            "        mem_w32(c, __out + 4u, (uint32_t)((int32_t)((int64_t)__y0 * __sh / 1920)));\n",
            "        mem_w32(c, __out + 8u, (uint32_t)(__hx + (int32_t)((int64_t)__x1 * __hw / 2560)));\n",
            "        mem_w32(c, __out + 12u,(uint32_t)((int32_t)((int64_t)__y1 * __sh / 1920)));\n",
            "    }\n",
            "    c->eax = __out;\n",
            "    c->eip = cpu_pop32(c); c->esp += 8u; return;\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0053_40f0 {
        // Skip the unskippable 10-second splash screen busy-wait (`0x2710` ms) so normal launch reaches the Main Menu immediately.
        return concat!(
            "void sub_005340f0(CpuState *c) {\n",
            "    c->eip = cpu_pop32(c);\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0061_93d0 {
        // DK2 QMixer MMX memcpy(dst, src, len) (cdecl)
        return concat!(
            "void sub_006193d0(CpuState *c) {\n",
            "    uint32_t __dst = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __src = mem_r32(c, c->esp + 8u);\n",
            "    uint32_t __len = mem_r32(c, c->esp + 12u);\n",
            "    if (__len && (uint64_t)__dst + __len <= c->mem_size && (uint64_t)__src + __len <= c->mem_size) {\n",
            "        memmove(c->mem + __dst, c->mem + __src, __len);\n",
            "    }\n",
            "    c->eip = cpu_pop32(c);\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0063_5a60 {
        // MSVC `memmove` / `memcpy` (uses negative-index backward jump table `jmp *0x635cf0(,%ecx,4)`)
        return concat!(
            "void sub_00635a60(CpuState *c) {\n",
            "    uint32_t __dst = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __src = mem_r32(c, c->esp + 8u);\n",
            "    uint32_t __len = mem_r32(c, c->esp + 12u);\n",
            "    if (__len && (uint64_t)__dst + __len <= c->mem_size && (uint64_t)__src + __len <= c->mem_size) {\n",
            "        memmove(c->mem + __dst, c->mem + __src, __len);\n",
            "    }\n",
            "    c->eax = __dst;\n",
            "    c->eip = cpu_pop32(c);\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0063_6a00 {
        // MSVC `strcpy` (jumps into mid-function `0x00636a71` inside `strcat`)
        return concat!(
            "void sub_00636a00(CpuState *c) {\n",
            "    uint32_t __dst = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __src = mem_r32(c, c->esp + 8u);\n",
            "    if (__dst && __src && __dst < c->mem_size && __src < c->mem_size) {\n",
            "        strcpy((char *)(c->mem + __dst), (const char *)(c->mem + __src));\n",
            "    }\n",
            "    c->eax = __dst;\n",
            "    c->eip = cpu_pop32(c);\n",
            "}\n\n"
        )
        .to_string();
    }
    if func.start_va == 0x0063_6a10 {
        // MSVC `strcat`
        return concat!(
            "void sub_00636a10(CpuState *c) {\n",
            "    uint32_t __dst = mem_r32(c, c->esp + 4u);\n",
            "    uint32_t __src = mem_r32(c, c->esp + 8u);\n",
            "    if (__dst && __src && __dst < c->mem_size && __src < c->mem_size) {\n",
            "        strcat((char *)(c->mem + __dst), (const char *)(c->mem + __src));\n",
            "    }\n",
            "    c->eax = __dst;\n",
            "    c->eip = cpu_pop32(c);\n",
            "}\n\n"
        )
        .to_string();
    }
    let len = (func.end_va - func.start_va) as usize;
    let bytes = pe.slice_va(func.start_va, len).unwrap_or(&[]);

    // Pass 1: decode all instructions & collect intra-function branch label targets
    let mut decoder = Decoder::with_ip(32, bytes, func.start_va as u64, DecoderOptions::NONE);
    let mut instrs = Vec::new();
    let mut labels = BTreeSet::new();
    let mut valid_ips = HashSet::new();
    let mut jump_tables: BTreeMap<u32, Vec<u32>> = BTreeMap::new();

    while decoder.can_decode() {
        let instr = decoder.decode();
        let ip = instr.ip() as u32;
        if ip >= func.end_va {
            break;
        }
        valid_ips.insert(ip);
        if matches!(
            instr.flow_control(),
            FlowControl::ConditionalBranch | FlowControl::UnconditionalBranch
        ) && matches!(instr.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16)
        {
            let target = instr.near_branch32();
            if target >= func.start_va && target < func.end_va {
                labels.insert(target);
            }
        } else if instr.mnemonic() == Mnemonic::Jmp
            && instr.op0_kind() == OpKind::Memory
            && instr.memory_base() == Register::None
            && instr.memory_index() != Register::None
            && instr.memory_index_scale() == 4
            && instr.memory_displacement32() != 0
        {
            // MSVC switch jump table: `jmp dword ptr [reg*4 + table_va]`
            let table_va = instr.memory_displacement32();
            if let Some(tbytes) = pe.slice_va(table_va, 256 * 4) {
                let mut cases = Vec::new();
                for chunk in tbytes.chunks_exact(4) {
                    let target = u32::from_le_bytes([chunk[0], chunk[1], chunk[2], chunk[3]]);
                    if target >= func.start_va && target < func.end_va {
                        cases.push(target);
                        labels.insert(target);
                    } else {
                        break;
                    }
                }
                if !cases.is_empty() {
                    cases.sort_unstable();
                    cases.dedup();
                    jump_tables.insert(ip, cases);
                }
            }
        }
        instrs.push(instr);
    }

    let live_flags = compute_live_flags(&instrs, &jump_tables);

    let mut out = String::with_capacity(instrs.len() * 48 + 128);
    let _ = writeln!(out, "void sub_{:08x}(CpuState *c) {{", func.start_va);
    let mut fmt = FastFormatter::new();
    let mut text = String::new();

    for (instr_idx, instr) in instrs.iter().enumerate() {
        let ip = instr.ip() as u32;
        if labels.contains(&ip) {
            let _ = writeln!(out, "L_{ip:08x}:;");
        }
        stats.total_instrs += 1;
        // Widescreen & configurable cursor scaling (DK2_CURSOR_SCALE, default auto capped at 1.5x):
        // Replace raw screen_w ([0x00756eec]) and screen_h ([0x00756ef0]) reads in cursor loader &
        // cursor overlay/held-creature renderers (and screen_w cursor-offset read in drawTooltip)
        // with win32_cursor_ref_dim(sw, sh, is_height).
        let is_cursor_fn = matches!(
            func.start_va,
            0x0040_c710
                | 0x0040_cae0
                | 0x0040_cfe0
                | 0x0040_d310
                | 0x0040_d450
                | 0x0040_d670
        );
        let is_tooltip_fn = func.start_va == 0x0042_e590;
        if (is_cursor_fn || is_tooltip_fn)
            && instr.mnemonic() == Mnemonic::Mov
            && instr.op0_kind() == OpKind::Register
            && instr.op1_kind() == OpKind::Memory
            && instr.memory_base() == Register::None
            && instr.memory_index() == Register::None
            && (instr.memory_displacement32() == 0x0075_6eec
                || (is_cursor_fn && instr.memory_displacement32() == 0x0075_6ef0))
        {
            let is_h = if instr.memory_displacement32() == 0x0075_6ef0 {
                "true"
            } else {
                "false"
            };
            let expr = format!("win32_cursor_ref_dim(__sw, __sh, {is_h})");
            if let Some(dst) = reg_write(instr.op0_register(), &expr) {
                let _ = writeln!(
                    out,
                    "    {{ int32_t __sw = (int32_t)mem_r32(c, 0x00756eecu), __sh = (int32_t)mem_r32(c, 0x00756ef0u); {dst}; }}"
                );
                stats.lifted_instrs += 1;
                continue;
            }
        }
        // Fix PickAxe cursor hotspots in sub_0040c710 (cursor table at 0x0068f638, stride 0x34):
        // DKII.EXE has PickAxeHold (0x0068f708) at (4, 51) (below the blade) and
        // PickAxeTag / PickAxeHoldTagging (0x0068f73c / 0x0068f770) at (7, 30) (base of the head).
        // Align each to the actual pointy tip of the pickaxe blade before scaling.
        if func.start_va == 0x0040_c710 && ip == 0x0040_c83e {
            let _ = writeln!(
                out,
                "    if (c->esi == 0x0068f708u) {{ mem_w32(c, c->esi + 0x10u, 1u); mem_w32(c, c->esi + 0x14u, 33u); }} else if (c->esi == 0x0068f73cu || c->esi == 0x0068f770u) {{ mem_w32(c, c->esi + 0x10u, 11u); mem_w32(c, c->esi + 0x14u, 51u); }}"
            );
        }
        // Widescreen HUD hit-testing in CWindowManager::isMouseOverWindow (0x0052bfc0)
        // and CWindowManager::onMouseEvent (0x0052c0a0): map mouse X into centered 4:3 HUD space.
        if func.start_va == 0x0052_bfc0
            && instr.mnemonic() == Mnemonic::Idiv
            && instr.op0_kind() == OpKind::Register
            && instr.op0_register() == Register::ESI
        {
            let _ = writeln!(
                out,
                "    {{ int32_t __sw = (int32_t)c->esi, __sh = (int32_t)mem_r32(c, 0x00756ef0u), __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw, __hx = (__sw - __hw) / 2, __mx = (int32_t)mem_r32(c, c->ecx + 0xacu); c->eax = (__hw > 0) ? (uint32_t)(int32_t)((int64_t)(__mx - __hx) * 2560 / __hw) : 0u; }}"
            );
            stats.lifted_instrs += 1;
            continue;
        }
        if func.start_va == 0x0052_c0a0
            && instr.mnemonic() == Mnemonic::Idiv
            && instr.op0_kind() == OpKind::Register
            && instr.op0_register() == Register::ECX
        {
            let _ = writeln!(
                out,
                "    {{ int32_t __sw = (int32_t)c->ecx, __sh = (int32_t)mem_r32(c, 0x00756ef0u), __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw, __hx = (__sw - __hw) / 2, __mx = (int32_t)mem_r32(c, c->esp + 0x24u); c->eax = (__hw > 0) ? (uint32_t)(int32_t)((int64_t)(__mx - __hx) * 2560 / __hw) : 0u; }}"
            );
            stats.lifted_instrs += 1;
            continue;
        }
        // Widescreen bottom HUD chrome framing:
        // 1) sub_00418ee0: cap bottom wooden divider to [hud_x0 .. hud_x0 + hud_w) and fix dark metal
        //    bar width to 0x1e0/2 = 0xf0 virtual units (0x820..0xa00) so flashing info icons are uncovered.
        if func.start_va == 0x0041_8ee0 {
            if instr.mnemonic() == Mnemonic::Mov
                && instr.op0_kind() == OpKind::Register
                && instr.op0_register() == Register::EBX
                && instr.op1_kind() == OpKind::Memory
                && instr.memory_displacement32() == 0x0000_10ca
            {
                let _ = writeln!(
                    out,
                    "    {{ int32_t __sw = (int32_t)mem_r32(c, c->ebp + 0x10cau), __sh = (int32_t)mem_r32(c, c->ebp + 0x10ceu); c->ebx = (uint32_t)((__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw); }}"
                );
                stats.lifted_instrs += 1;
                continue;
            }
            if ip == 0x0041_9041
                && instr.mnemonic() == Mnemonic::Push
                && instr.op0_kind() == OpKind::Register
                && instr.op0_register() == Register::ECX
            {
                let _ = writeln!(
                    out,
                    "    {{ int32_t __sw = (int32_t)mem_r32(c, 0x00756eecu), __sh = (int32_t)mem_r32(c, 0x00756ef0u), __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw, __hx = (__sw - __hw) / 2; cpu_push32(c, (uint32_t)((int32_t)c->ecx + __hx)); }}"
                );
                stats.lifted_instrs += 1;
                continue;
            }
            if instr.mnemonic() == Mnemonic::Lea
                && instr.op0_kind() == OpKind::Register
                && instr.op0_register() == Register::EDI
                && instr.memory_displacement32() == 0xffff_f7e0
            {
                let _ = writeln!(out, "    c->edi = 0x000001e0u;");
                stats.lifted_instrs += 1;
                continue;
            }
        }
        // 2) sub_004224b0: cap bottom grey stone panel to hud_x0 + hud_w and clip the last tile cleanly.
        if func.start_va == 0x0042_24b0 {
            if instr.mnemonic() == Mnemonic::Mov
                && instr.op0_kind() == OpKind::Register
                && instr.op0_register() == Register::EBX
                && instr.op1_kind() == OpKind::Memory
                && instr.memory_displacement32() == 0x0000_10ca
            {
                let _ = writeln!(
                    out,
                    "    {{ int32_t __sw = (int32_t)mem_r32(c, c->esi + 0x10cau), __sh = (int32_t)mem_r32(c, c->esi + 0x10ceu), __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw; c->ebx = (uint32_t)((__sw - __hw) / 2 + __hw); }}"
                );
                stats.lifted_instrs += 1;
                continue;
            }
            if ip == 0x0042_25a9 {
                let _ = writeln!(
                    out,
                    "    {{ int32_t __rem = (int32_t)c->ebx - (int32_t)c->esi; int32_t __tw = (int32_t)mem_r32(c, c->esp + 0x18u); if (__rem > 0 && __rem < __tw) mem_w32(c, c->esp + 0x2cu, (uint32_t)__rem); }}"
                );
            }
        }
        // Modern default camera keybindings in CPlayerSettings::initDefaultKeys (sub_005604c0):
        //   W/A/S/D -> Camera Pan (Up/Left/Down/Right, Actions 16..19; also Possession movement)
        //   Q/E     -> Rotate View Left/Right (Actions 22..23)
        //   Y       -> Toggle Ally Window (Action 36, freed from A; Alt+A and Ctrl+S untouched)
        if func.start_va == 0x0056_04c0 && ip == 0x0056_0810 {
            let _ = writeln!(out, "    mem_w32(c, c->esi + 0x000002e3u, 0x00000011u); /* Up: DIK_W */");
            let _ = writeln!(out, "    mem_w32(c, c->esi + 0x000002ebu, 0x0000001fu); /* Down: DIK_S */");
            let _ = writeln!(out, "    mem_w32(c, c->esi + 0x000002f3u, 0x0000001eu); /* Left: DIK_A */");
            let _ = writeln!(out, "    mem_w32(c, c->esi + 0x000002fbu, 0x00000020u); /* Right: DIK_D */");
            let _ = writeln!(out, "    mem_w32(c, c->esi + 0x00000313u, 0x00000010u); /* Rotate Left: DIK_Q */");
            let _ = writeln!(out, "    mem_w32(c, c->esi + 0x0000031bu, 0x00000012u); /* Rotate Right: DIK_E */");
            let _ = writeln!(out, "    mem_w32(c, c->esi + 0x00000383u, 0x00000015u); /* Toggle Ally Window: DIK_Y */");
        }
        // Tiled 2D text overlay surfaces (sub_0042c7d0 / sub_0042cdf0 / sub_0042cee0):
        // The original struct only holds 146 inline 128x32 tile handles at [obj + 0x004..0x24b], which overflows
        // above 1024x768 (e.g. 1920x960 = 450 tiles at 3440x1440) and destroys the Options menu background & text.
        // Allocate the tile handle array immediately after pixel_bytes in the same heap block and store its pointer at [obj + 0x004].
        if func.start_va == 0x0042_c7d0 {
            if ip == 0x0042_c838 {
                let _ = writeln!(
                    out,
                    "    cpu_push32(c, (uint32_t)(c->edx + mem_r32(c, c->ebx + 0x0000027fu) * mem_r32(c, c->ebx + 0x00000283u) * 4u));"
                );
                stats.lifted_instrs += 1;
                continue;
            }
            if ip == 0x0042_c85d {
                let _ = writeln!(
                    out,
                    "    mem_w32(c, c->ebx + 0x00000004u, (uint32_t)(c->eax + mem_r32(c, c->ebx + 0x00000293u)));"
                );
            }
            if ip == 0x0042_c8a2 {
                let _ = writeln!(
                    out,
                    "    c->ecx = (uint32_t)(mem_r32(c, c->ebx + 0x00000004u) + (c->eax * 4u));"
                );
                stats.lifted_instrs += 1;
                continue;
            }
        }
        if func.start_va == 0x0042_cdf0 && ip == 0x0042_ce95 {
            let _ = writeln!(
                out,
                "    c->eax = mem_r32(c, (uint32_t)(mem_r32(c, c->esi + 0x00000004u) + (c->eax * 4u)));"
            );
            stats.lifted_instrs += 1;
            continue;
        }
        if func.start_va == 0x0042_cee0 && ip == 0x0042_cf82 {
            let _ = writeln!(
                out,
                "    c->eax = mem_r32(c, (uint32_t)(mem_r32(c, c->edi + 0x00000004u) + (c->edx * 4u)));"
            );
            stats.lifted_instrs += 1;
            continue;
        }
        // In widescreen, the Options overlay surface (this + 0x2737) is blitted at x = hud_x0 (0x0041a085),
        // while callers pass screen-space X (including + hud_x0 from sub_0052c630) to sub_0042cb60.
        // Convert X back to surface-local coordinates [0 .. hud_w) to avoid double-offsetting by hud_x0.
        if func.start_va == 0x0042_cb60 && ip == 0x0042_cbe8 {
            let _ = writeln!(
                out,
                "    if (c->esi == c->edi + 0x00002737u) {{ int32_t __sw = (int32_t)mem_r32(c, c->edi + 0x10cau), __sh = (int32_t)mem_r32(c, c->edi + 0x10ceu), __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw, __hx = (__sw - __hw) / 2; int32_t __x = (int32_t)mem_r32(c, c->esp + 0xccu); if (__hx > 0 && __x >= __hx) mem_w32(c, c->esp + 0xccu, (uint32_t)(__x - __hx)); }}"
            );
        }
        // In widescreen, Load/Save file list text (sub_0054f160) sets its clip rect (sub_005b35b0) and
        // draws save names (sub_0062cae0) directly onto the 4:3 Options overlay surface using screen-space X
        // (+ hud_x0 from sub_0052c630). Shift clip rect and text X back to surface-local [0 .. hud_w).
        if func.start_va == 0x0054_f160 && ip == 0x0054_f259 {
            let _ = writeln!(
                out,
                "    {{ int32_t __sw = (int32_t)mem_r32(c, 0x00756eecu), __sh = (int32_t)mem_r32(c, 0x00756ef0u), __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw, __hx = (__sw - __hw) / 2, __sfw = (int32_t)mem_r32(c, 0x0079d058u) - (int32_t)mem_r32(c, 0x0079d050u); if (__hx > 0 && __sfw > 0 && __sfw <= __hw) {{ uint32_t __r = mem_r32(c, c->esp); int32_t __x0 = (int32_t)mem_r32(c, __r + 0u), __x1 = (int32_t)mem_r32(c, __r + 8u); if (__x0 >= __hx) {{ mem_w32(c, __r + 0u, (uint32_t)(__x0 - __hx)); mem_w32(c, __r + 8u, (uint32_t)(__x1 - __hx)); }} }} }}"
            );
        }
        if func.start_va == 0x0054_f160 && ip == 0x0054_f364 {
            let _ = writeln!(
                out,
                "    {{ int32_t __sw = (int32_t)mem_r32(c, 0x00756eecu), __sh = (int32_t)mem_r32(c, 0x00756ef0u), __hw = (__sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw, __hx = (__sw - __hw) / 2, __sfw = (int32_t)mem_r32(c, 0x0079d058u) - (int32_t)mem_r32(c, 0x0079d050u); if (__hx > 0 && __sfw > 0 && __sfw <= __hw) {{ int32_t __x0 = (int32_t)mem_r32(c, c->esp + 0x1cu); if (__x0 >= __hx) mem_w32(c, c->esp + 0x1cu, (uint32_t)(__x0 - __hx)); }} }}"
            );
        }
        // Disable mouse screen-edge border scrolling (sub_00406df0 @ 0x00406e5e..0x00406eba).
        // Skipping directly to L_00406eba suppresses both action 0x7e and the scroll_vx/scroll_vy
        // momentum (action 0x03) while leaving keyboard scrolling (WASD / arrows) completely intact.
        if func.start_va == 0x0040_6df0 && ip == 0x0040_6e5e {
            let _ = writeln!(out, "    if (recomp_cfg_disable_border_scroll()) goto L_00406eba;");
        }
        // Frame-rate-independent keyboard camera pan speed (respects native Options -> Scroll Speed
        // at 0x00759c25 while normalizing action 0x03 momentum to 30 FPS and applying key_pan_speed).
        if func.start_va == 0x0040_6df0 && ip == 0x0040_704e {
            let _ = writeln!(
                out,
                "    {{ uint32_t __p = mem_r32(c, c->esp); mem_w32(c, __p + 0u, (uint32_t)recomp_scale_key_pan_vel((int32_t)mem_r32(c, __p + 0u))); mem_w32(c, __p + 4u, (uint32_t)recomp_scale_key_pan_vel((int32_t)mem_r32(c, __p + 4u))); }}"
            );
        }
        if func.start_va == 0x0044_2140 && ip == 0x0044_2182 {
            let _ = writeln!(out, "    c->edi = recomp_scale_key_pan_dt(c->edi);");
        }
        // Prevent infinite shutdown spinlocks waiting for stubbed CreateThread/_beginthread workers:
        // 1) sub_0060d630 (Sound/Speech Manager dtor) spins on *(uint8_t*)(esi + 0x38) == 0 (thread 0x0060d4a0).
        if func.start_va == 0x0060_d630 && ip == 0x0060_d64a {
            let _ = writeln!(out, "    mem_w8(c, (uint32_t)(c->esi + 0x00000038u), 1u);");
        }
        // 2) sub_006183f0 (QMixer Stream Manager dtor) spins on (stream_mgr->flags & 2) != 0 (thread 0x00618190).
        if func.start_va == 0x0061_83f0 && ip == 0x0061_840c {
            let _ = writeln!(
                out,
                "    {{ uint32_t __sm = mem_r32(c, (uint32_t)(c->esi + 0x0000000cu)); if (__sm) mem_w32(c, __sm + 0x0000000cu, mem_r32(c, __sm + 0x0000000cu) & ~2u); }}"
            );
        }
        // 3) sub_005ac250 (worker thread 0x005abef0 dtor) spins on InterlockedExchange(esi + 0x3c0, 0) == 0.
        if func.start_va == 0x005a_c250 && ip == 0x005a_c272 {
            let _ = writeln!(out, "    goto L_005ac28b;");
        }
        // True Hor+ Widescreen/Ultrawide 3D FOV:
        // DK2 computes perspective focal length as screen_w / (2 * tan(fov/2)), which zooms IN vertically (Vert-)
        // on widescreen/ultrawide displays. Use 4:3 reference width (sh * 4 / 3) so vertical FOV matches 4:3
        // and horizontal FOV expands naturally across the wider screen.
        if (func.start_va == 0x0044_d8f0 && ip == 0x0044_da16)
            || (func.start_va == 0x0059_8880 && (ip == 0x0059_8cdd || ip == 0x0059_8ffe))
        {
            let _ = writeln!(
                out,
                "    {{ int32_t __sw = (int32_t)mem_r32(c, 0x00756eecu), __sh = (int32_t)mem_r32(c, 0x00756ef0u); c->eax = (uint32_t)((recomp_cfg_hor_plus_fov() && __sw * 3 > __sh * 4) ? (__sh * 4 / 3) : __sw); }}"
            );
            stats.lifted_instrs += 1;
            continue;
        }
        if emit_instr(&mut out, instr, func, &valid_ips, known_funcs, &jump_tables, live_flags[instr_idx]) {
            stats.lifted_instrs += 1;
        } else {
            stats.unimplemented_instrs += 1;
            text.clear();
            fmt.format(instr, &mut text);
            let safe = text.replace('"', "'");
            let _ = writeln!(out, "    recomp_unimplemented(c, 0x{ip:08x}u, \"{safe}\");");
        }
    }

    // If control can fall through past func.end_va into the next discovered function,
    // emit a tail-call fallthrough so registers/stack are preserved seamlessly.
    if known_funcs.contains(&func.end_va) {
        let last_real = instrs
            .iter()
            .rev()
            .find(|ins| !matches!(ins.mnemonic(), Mnemonic::Nop | Mnemonic::Int3));
        let falls_through = match last_real {
            Some(ins) => !matches!(
                ins.flow_control(),
                FlowControl::Return | FlowControl::UnconditionalBranch | FlowControl::IndirectBranch
            ),
            None => true,
        };
        if falls_through {
            let _ = writeln!(out, "    sub_{:08x}(c); return;", func.end_va);
        }
    }

    let _ = writeln!(out, "}}\n");
    out
}

fn reg_read(reg: Register) -> Option<String> {
    Some(match reg {
        Register::EAX => "c->eax".into(),
        Register::ECX => "c->ecx".into(),
        Register::EDX => "c->edx".into(),
        Register::EBX => "c->ebx".into(),
        Register::ESP => "c->esp".into(),
        Register::EBP => "c->ebp".into(),
        Register::ESI => "c->esi".into(),
        Register::EDI => "c->edi".into(),
        Register::AX => "r16(c->eax)".into(),
        Register::CX => "r16(c->ecx)".into(),
        Register::DX => "r16(c->edx)".into(),
        Register::BX => "r16(c->ebx)".into(),
        Register::SP => "r16(c->esp)".into(),
        Register::BP => "r16(c->ebp)".into(),
        Register::SI => "r16(c->esi)".into(),
        Register::DI => "r16(c->edi)".into(),
        Register::AL => "r8_lo(c->eax)".into(),
        Register::CL => "r8_lo(c->ecx)".into(),
        Register::DL => "r8_lo(c->edx)".into(),
        Register::BL => "r8_lo(c->ebx)".into(),
        Register::AH => "r8_hi(c->eax)".into(),
        Register::CH => "r8_hi(c->ecx)".into(),
        Register::DH => "r8_hi(c->edx)".into(),
        Register::BH => "r8_hi(c->ebx)".into(),
        _ => return None,
    })
}

fn reg_write(reg: Register, val: &str) -> Option<String> {
    Some(match reg {
        Register::EAX => format!("c->eax = (uint32_t)({val})"),
        Register::ECX => format!("c->ecx = (uint32_t)({val})"),
        Register::EDX => format!("c->edx = (uint32_t)({val})"),
        Register::EBX => format!("c->ebx = (uint32_t)({val})"),
        Register::ESP => format!("c->esp = (uint32_t)({val})"),
        Register::EBP => format!("c->ebp = (uint32_t)({val})"),
        Register::ESI => format!("c->esi = (uint32_t)({val})"),
        Register::EDI => format!("c->edi = (uint32_t)({val})"),
        Register::AX => format!("w16(&c->eax, (uint16_t)({val}))"),
        Register::CX => format!("w16(&c->ecx, (uint16_t)({val}))"),
        Register::DX => format!("w16(&c->edx, (uint16_t)({val}))"),
        Register::BX => format!("w16(&c->ebx, (uint16_t)({val}))"),
        Register::SP => format!("w16(&c->esp, (uint16_t)({val}))"),
        Register::BP => format!("w16(&c->ebp, (uint16_t)({val}))"),
        Register::SI => format!("w16(&c->esi, (uint16_t)({val}))"),
        Register::DI => format!("w16(&c->edi, (uint16_t)({val}))"),
        Register::AL => format!("w8_lo(&c->eax, (uint8_t)({val}))"),
        Register::CL => format!("w8_lo(&c->ecx, (uint8_t)({val}))"),
        Register::DL => format!("w8_lo(&c->edx, (uint8_t)({val}))"),
        Register::BL => format!("w8_lo(&c->ebx, (uint8_t)({val}))"),
        Register::AH => format!("w8_hi(&c->eax, (uint8_t)({val}))"),
        Register::CH => format!("w8_hi(&c->ecx, (uint8_t)({val}))"),
        Register::DH => format!("w8_hi(&c->edx, (uint8_t)({val}))"),
        Register::BH => format!("w8_hi(&c->ebx, (uint8_t)({val}))"),
        _ => return None,
    })
}

fn op_bits(instr: &Instruction, op: u32) -> Option<u32> {
    match instr.op_kind(op) {
        OpKind::Register => Some(instr.op_register(op).size() as u32 * 8),
        OpKind::Memory => {
            let sz = instr.memory_size().size();
            if sz > 0 { Some(sz as u32 * 8) } else { Some(32) }
        }
        OpKind::Immediate8 | OpKind::Immediate8_2nd => Some(8),
        OpKind::Immediate16 => Some(16),
        OpKind::Immediate32 | OpKind::Immediate8to32 => Some(32),
        OpKind::Immediate8to16 => Some(16),
        _ => None,
    }
}

fn mem_ea(instr: &Instruction) -> Option<String> {
    let mut parts = Vec::new();
    if instr.segment_prefix() == Register::FS {
        parts.push("c->fs_base".to_string());
    }
    let base = instr.memory_base();
    if base != Register::None {
        parts.push(reg_read(base)?);
    }
    let index = instr.memory_index();
    if index != Register::None {
        let idx_expr = reg_read(index)?;
        let scale = instr.memory_index_scale();
        if scale > 1 {
            parts.push(format!("({idx_expr} * {scale}u)"));
        } else {
            parts.push(idx_expr);
        }
    }
    let disp = instr.memory_displacement32();
    if disp != 0 || parts.is_empty() {
        parts.push(format!("0x{disp:08x}u"));
    }
    Some(format!("(uint32_t)({})", parts.join(" + ")))
}

fn read_op(instr: &Instruction, op: u32, bits: u32) -> Option<String> {
    match instr.op_kind(op) {
        OpKind::Register => reg_read(instr.op_register(op)),
        OpKind::Memory => {
            let ea = mem_ea(instr)?;
            Some(match bits {
                8 => format!("mem_r8(c, {ea})"),
                16 => format!("mem_r16(c, {ea})"),
                32 => format!("mem_r32(c, {ea})"),
                64 => format!("mem_r64(c, {ea})"),
                _ => return None,
            })
        }
        OpKind::Immediate8 => Some(format!("0x{:02x}u", instr.immediate8())),
        OpKind::Immediate16 => Some(format!("0x{:04x}u", instr.immediate16())),
        OpKind::Immediate32 => Some(format!("0x{:08x}u", instr.immediate32())),
        OpKind::Immediate8to16 => Some(format!("0x{:04x}u", instr.immediate8to16() as u16)),
        OpKind::Immediate8to32 => Some(format!("0x{:08x}u", instr.immediate8to32() as u32)),
        OpKind::Immediate8_2nd => Some(format!("0x{:02x}u", instr.immediate8_2nd())),
        _ => None,
    }
}

fn write_op(instr: &Instruction, op: u32, bits: u32, val: &str) -> Option<String> {
    match instr.op_kind(op) {
        OpKind::Register => reg_write(instr.op_register(op), val),
        OpKind::Memory => {
            let ea = mem_ea(instr)?;
            Some(match bits {
                8 => format!("mem_w8(c, {ea}, (uint8_t)({val}))"),
                16 => format!("mem_w16(c, {ea}, (uint16_t)({val}))"),
                32 => format!("mem_w32(c, {ea}, (uint32_t)({val}))"),
                64 => format!("mem_w64(c, {ea}, (uint64_t)({val}))"),
                _ => return None,
            })
        }
        _ => None,
    }
}

fn cond_expr(m: Mnemonic) -> Option<&'static str> {
    Some(match m {
        Mnemonic::Jo | Mnemonic::Seto | Mnemonic::Cmovo => "c->of",
        Mnemonic::Jno | Mnemonic::Setno | Mnemonic::Cmovno => "!c->of",
        Mnemonic::Jb | Mnemonic::Setb | Mnemonic::Cmovb => "c->cf",
        Mnemonic::Jae | Mnemonic::Setae | Mnemonic::Cmovae => "!c->cf",
        Mnemonic::Je | Mnemonic::Sete | Mnemonic::Cmove => "c->zf",
        Mnemonic::Jne | Mnemonic::Setne | Mnemonic::Cmovne => "!c->zf",
        Mnemonic::Jbe | Mnemonic::Setbe | Mnemonic::Cmovbe => "(c->cf || c->zf)",
        Mnemonic::Ja | Mnemonic::Seta | Mnemonic::Cmova => "(!c->cf && !c->zf)",
        Mnemonic::Js | Mnemonic::Sets | Mnemonic::Cmovs => "c->sf",
        Mnemonic::Jns | Mnemonic::Setns | Mnemonic::Cmovns => "!c->sf",
        Mnemonic::Jp | Mnemonic::Setp | Mnemonic::Cmovp => "c->pf",
        Mnemonic::Jnp | Mnemonic::Setnp | Mnemonic::Cmovnp => "!c->pf",
        Mnemonic::Jl | Mnemonic::Setl | Mnemonic::Cmovl => "(c->sf != c->of)",
        Mnemonic::Jge | Mnemonic::Setge | Mnemonic::Cmovge => "(c->sf == c->of)",
        Mnemonic::Jle | Mnemonic::Setle | Mnemonic::Cmovle => "(c->zf || (c->sf != c->of))",
        Mnemonic::Jg | Mnemonic::Setg | Mnemonic::Cmovg => "(!c->zf && (c->sf == c->of))",
        _ => return None,
    })
}

fn fpu_reg_idx(reg: Register) -> Option<i32> {
    Some(match reg {
        Register::ST0 => 0,
        Register::ST1 => 1,
        Register::ST2 => 2,
        Register::ST3 => 3,
        Register::ST4 => 4,
        Register::ST5 => 5,
        Register::ST6 => 6,
        Register::ST7 => 7,
        _ => return None,
    })
}

const FL_CF: u8 = 1 << 0;
const FL_ZF: u8 = 1 << 1;
const FL_SF: u8 = 1 << 2;
const FL_OF: u8 = 1 << 3;
const FL_PF: u8 = 1 << 4;
const FL_ALL: u8 = FL_CF | FL_ZF | FL_SF | FL_OF | FL_PF;

fn instr_flags_read(instr: &Instruction) -> u8 {
    match instr.mnemonic() {
        Mnemonic::Jo | Mnemonic::Seto | Mnemonic::Cmovo
        | Mnemonic::Jno | Mnemonic::Setno | Mnemonic::Cmovno => FL_OF,

        Mnemonic::Jb | Mnemonic::Setb | Mnemonic::Cmovb
        | Mnemonic::Jae | Mnemonic::Setae | Mnemonic::Cmovae
        | Mnemonic::Adc | Mnemonic::Sbb | Mnemonic::Cmc
        | Mnemonic::Rcl | Mnemonic::Rcr => FL_CF,

        Mnemonic::Je | Mnemonic::Sete | Mnemonic::Cmove
        | Mnemonic::Jne | Mnemonic::Setne | Mnemonic::Cmovne
        | Mnemonic::Loope | Mnemonic::Loopne => FL_ZF,

        Mnemonic::Jbe | Mnemonic::Setbe | Mnemonic::Cmovbe
        | Mnemonic::Ja | Mnemonic::Seta | Mnemonic::Cmova => FL_CF | FL_ZF,

        Mnemonic::Js | Mnemonic::Sets | Mnemonic::Cmovs
        | Mnemonic::Jns | Mnemonic::Setns | Mnemonic::Cmovns => FL_SF,

        Mnemonic::Jp | Mnemonic::Setp | Mnemonic::Cmovp
        | Mnemonic::Jnp | Mnemonic::Setnp | Mnemonic::Cmovnp => FL_PF,

        Mnemonic::Jl | Mnemonic::Setl | Mnemonic::Cmovl
        | Mnemonic::Jge | Mnemonic::Setge | Mnemonic::Cmovge => FL_SF | FL_OF,

        Mnemonic::Jle | Mnemonic::Setle | Mnemonic::Cmovle
        | Mnemonic::Jg | Mnemonic::Setg | Mnemonic::Cmovg => FL_ZF | FL_SF | FL_OF,

        Mnemonic::Lahf => FL_CF | FL_PF | FL_ZF | FL_SF,
        Mnemonic::Pushf | Mnemonic::Pushfd | Mnemonic::Pushfq => FL_ALL,

        Mnemonic::Iret | Mnemonic::Iretd => FL_ALL,
        _ => 0,
    }
}

fn instr_imm_u32(instr: &Instruction, op: u32) -> Option<u32> {
    match instr.op_kind(op) {
        OpKind::Immediate8 => Some(instr.immediate8() as u32),
        OpKind::Immediate8to16 => Some(instr.immediate8to16() as u16 as u32),
        OpKind::Immediate8to32 => Some(instr.immediate8to32() as u32),
        OpKind::Immediate16 => Some(instr.immediate16() as u32),
        OpKind::Immediate32 => Some(instr.immediate32()),
        _ => None,
    }
}

fn instr_flags_written(instr: &Instruction) -> u8 {
    match instr.mnemonic() {
        Mnemonic::Add | Mnemonic::Adc | Mnemonic::Sub | Mnemonic::Sbb
        | Mnemonic::Cmp | Mnemonic::Neg
        | Mnemonic::And | Mnemonic::Or | Mnemonic::Xor | Mnemonic::Test
        | Mnemonic::Popf | Mnemonic::Popfd | Mnemonic::Popfq => FL_ALL,

        Mnemonic::Inc | Mnemonic::Dec => FL_ZF | FL_SF | FL_OF | FL_PF,
        Mnemonic::Sahf => FL_CF | FL_PF | FL_ZF | FL_SF,
        Mnemonic::Clc | Mnemonic::Stc | Mnemonic::Bt | Mnemonic::Bts | Mnemonic::Btr | Mnemonic::Btc => FL_CF,
        Mnemonic::Imul | Mnemonic::Mul => FL_CF | FL_OF,
        Mnemonic::Bsf | Mnemonic::Bsr => FL_ZF,

        Mnemonic::Shl | Mnemonic::Sal | Mnemonic::Shr | Mnemonic::Sar => {
            if let Some(imm) = instr_imm_u32(instr, 1) {
                if (imm & 31) != 0 {
                    return FL_CF | FL_ZF | FL_SF | FL_PF;
                }
            }
            0
        }
        _ => 0,
    }
}

/// Exact intra-function backward dataflow liveness for EFLAGS (CF, ZF, SF, OF, PF).
/// Returns `live_after[i]`: bitmask of flags that may be read on some path after `instrs[i]`.
fn compute_live_flags(instrs: &[Instruction], jump_tables: &BTreeMap<u32, Vec<u32>>) -> Vec<u8> {
    let n = instrs.len();
    if n == 0 {
        return Vec::new();
    }
    let mut ip_to_idx: std::collections::HashMap<u32, usize> = std::collections::HashMap::with_capacity(n);
    for (i, ins) in instrs.iter().enumerate() {
        ip_to_idx.insert(ins.ip() as u32, i);
    }

    let reads: Vec<u8> = instrs.iter().map(instr_flags_read).collect();
    let writes: Vec<u8> = instrs.iter().map(instr_flags_written).collect();

    let mut live_before = vec![0u8; n];
    let mut live_after = vec![0u8; n];

    let mut changed = true;
    while changed {
        changed = false;
        for i in (0..n).rev() {
            let ins = &instrs[i];
            let ip = ins.ip() as u32;
            let mut after = 0u8;
            match ins.flow_control() {
                FlowControl::Next => {
                    after = if i + 1 < n { live_before[i + 1] } else { FL_ALL };
                }
                FlowControl::Call | FlowControl::IndirectCall => {
                    /* Standard x86 Win32 ABI: CF/ZF/SF/OF/PF are caller-saved scratch across calls. */
                    after = 0;
                }
                FlowControl::UnconditionalBranch => {
                    if matches!(ins.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16) {
                        let t = ins.near_branch32();
                        after = ip_to_idx.get(&t).map_or(FL_ALL, |&ti| live_before[ti]);
                    } else {
                        after = FL_ALL;
                    }
                }
                FlowControl::ConditionalBranch => {
                    after |= if i + 1 < n { live_before[i + 1] } else { FL_ALL };
                    if matches!(ins.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16) {
                        let t = ins.near_branch32();
                        after |= ip_to_idx.get(&t).map_or(FL_ALL, |&ti| live_before[ti]);
                    } else {
                        after = FL_ALL;
                    }
                }
                FlowControl::IndirectBranch => {
                    if let Some(targets) = jump_tables.get(&ip) {
                        for &t in targets {
                            after |= ip_to_idx.get(&t).map_or(FL_ALL, |&ti| live_before[ti]);
                        }
                    } else {
                        after = FL_ALL;
                    }
                }
                FlowControl::Return => {
                    after = 0;
                }
                FlowControl::Exception | FlowControl::Interrupt | FlowControl::XbeginXabortXend => {
                    after = FL_ALL;
                }
            }
            let before = (after & !writes[i]) | reads[i];
            if after != live_after[i] || before != live_before[i] {
                live_after[i] = after;
                live_before[i] = before;
                changed = true;
            }
        }
    }
    live_after
}

fn emit_instr(
    out: &mut String,
    instr: &Instruction,
    func: DiscoveredFunction,
    valid_ips: &HashSet<u32>,
    known_funcs: &HashSet<u32>,
    jump_tables: &BTreeMap<u32, Vec<u32>>,
    live_flags: u8,
) -> bool {
    let m = instr.mnemonic();
    match m {
        Mnemonic::Nop | Mnemonic::Fnop | Mnemonic::Wait | Mnemonic::Emms => {
            return true;
        }
        Mnemonic::Cpuid => {
            let _ = writeln!(
                out,
                "    if (c->eax == 0u) {{ c->eax = 1u; c->ebx = 0x756e6547u; c->edx = 0x49656e69u; c->ecx = 0x6c65746eu; }} else {{ c->eax = 0x00000651u; c->ebx = 0u; c->ecx = 0u; c->edx = 0x0103f9ffu; }}"
            );
            return true;
        }
        Mnemonic::Int3 => {
            let _ = writeln!(out, "    /* int3 */");
            return true;
        }
        Mnemonic::Mov => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let (Some(src), Some(dst)) = (read_op(instr, 1, bits), write_op(instr, 0, bits, "__v")) else {
                return false;
            };
            let _ = writeln!(out, "    {{ uint32_t __v = (uint32_t)({src}); {dst}; }}");
            return true;
        }
        Mnemonic::Movzx => {
            let (Some(db), Some(sb)) = (op_bits(instr, 0), op_bits(instr, 1)) else { return false };
            let (Some(src), Some(dst)) = (read_op(instr, 1, sb), write_op(instr, 0, db, "__v")) else {
                return false;
            };
            let _ = writeln!(out, "    {{ uint32_t __v = (uint32_t)({src}); {dst}; }}");
            return true;
        }
        Mnemonic::Movsx => {
            let (Some(db), Some(sb)) = (op_bits(instr, 0), op_bits(instr, 1)) else { return false };
            let Some(src) = read_op(instr, 1, sb) else { return false };
            let cast = if sb == 8 { "(uint32_t)(int32_t)(int8_t)" } else { "(uint32_t)(int32_t)(int16_t)" };
            let Some(dst) = write_op(instr, 0, db, "__v") else { return false };
            let _ = writeln!(out, "    {{ uint32_t __v = {cast}({src}); {dst}; }}");
            return true;
        }
        Mnemonic::Lea => {
            let Some(ea) = mem_ea(instr) else { return false };
            let Some(bits) = op_bits(instr, 0) else { return false };
            let Some(dst) = write_op(instr, 0, bits, &ea) else { return false };
            let _ = writeln!(out, "    {dst};");
            return true;
        }
        Mnemonic::Xchg => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let (Some(a), Some(b)) = (read_op(instr, 0, bits), read_op(instr, 1, bits)) else { return false };
            let (Some(wa), Some(wb)) = (write_op(instr, 0, bits, "__b"), write_op(instr, 1, bits, "__a")) else { return false };
            let _ = writeln!(out, "    {{ uint32_t __a = {a}; uint32_t __b = {b}; {wa}; {wb}; }}");
            return true;
        }
        Mnemonic::Bswap => {
            let Some(src) = read_op(instr, 0, 32) else { return false };
            let Some(dst) = write_op(instr, 0, 32, "__builtin_bswap32(__v)") else { return false };
            let _ = writeln!(out, "    {{ uint32_t __v = {src}; {dst}; }}");
            return true;
        }
        Mnemonic::Push => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let Some(src) = read_op(instr, 0, bits) else { return false };
            if bits == 16 {
                let _ = writeln!(out, "    cpu_push16(c, (uint16_t)({src}));");
            } else {
                let _ = writeln!(out, "    cpu_push32(c, (uint32_t)({src}));");
            }
            return true;
        }
        Mnemonic::Pop => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let pop_expr = if bits == 16 { "cpu_pop16(c)" } else { "cpu_pop32(c)" };
            let Some(dst) = write_op(instr, 0, bits, "__v") else { return false };
            let _ = writeln!(out, "    {{ uint32_t __v = {pop_expr}; {dst}; }}");
            return true;
        }
        Mnemonic::Pushad => {
            let _ = writeln!(
                out,
                "    {{ uint32_t __sp = c->esp; cpu_push32(c, c->eax); cpu_push32(c, c->ecx); cpu_push32(c, c->edx); cpu_push32(c, c->ebx); cpu_push32(c, __sp); cpu_push32(c, c->ebp); cpu_push32(c, c->esi); cpu_push32(c, c->edi); }}"
            );
            return true;
        }
        Mnemonic::Popad => {
            let _ = writeln!(
                out,
                "    c->edi = cpu_pop32(c); c->esi = cpu_pop32(c); c->ebp = cpu_pop32(c); (void)cpu_pop32(c); c->ebx = cpu_pop32(c); c->edx = cpu_pop32(c); c->ecx = cpu_pop32(c); c->eax = cpu_pop32(c);"
            );
            return true;
        }
        Mnemonic::Pushfd => {
            let _ = writeln!(
                out,
                "    cpu_push32(c, (c->cf) | (c->pf << 2) | (c->zf << 6) | (c->sf << 7) | (c->df << 10) | (c->of << 11) | 0x202u);"
            );
            return true;
        }
        Mnemonic::Popfd => {
            let _ = writeln!(
                out,
                "    {{ uint32_t __f = cpu_pop32(c); c->cf = __f & 1u; c->pf = (__f >> 2) & 1u; c->zf = (__f >> 6) & 1u; c->sf = (__f >> 7) & 1u; c->df = (__f >> 10) & 1u; c->of = (__f >> 11) & 1u; }}"
            );
            return true;
        }
        Mnemonic::Leave => {
            let _ = writeln!(out, "    c->esp = c->ebp; c->ebp = cpu_pop32(c);");
            return true;
        }
        Mnemonic::Cdq => {
            let _ = writeln!(out, "    c->edx = ((int32_t)c->eax < 0) ? 0xFFFFFFFFu : 0u;");
            return true;
        }
        Mnemonic::Cwde => {
            let _ = writeln!(out, "    c->eax = (uint32_t)(int32_t)(int16_t)r16(c->eax);");
            return true;
        }
        Mnemonic::Cbw => {
            let _ = writeln!(out, "    w16(&c->eax, (uint16_t)(int16_t)(int8_t)r8_lo(c->eax));");
            return true;
        }
        Mnemonic::Cwd => {
            let _ = writeln!(out, "    w16(&c->edx, ((int16_t)r16(c->eax) < 0) ? 0xFFFFu : 0u);");
            return true;
        }
        Mnemonic::Cld => { let _ = writeln!(out, "    c->df = 0;"); return true; }
        Mnemonic::Std => { let _ = writeln!(out, "    c->df = 1;"); return true; }
        Mnemonic::Clc => { let _ = writeln!(out, "    c->cf = 0;"); return true; }
        Mnemonic::Stc => { let _ = writeln!(out, "    c->cf = 1;"); return true; }
        Mnemonic::Cmc => { let _ = writeln!(out, "    c->cf ^= 1u;"); return true; }
        Mnemonic::Sahf => {
            let _ = writeln!(
                out,
                "    {{ uint8_t __ah = r8_hi(c->eax); c->cf = __ah & 1u; c->pf = (__ah >> 2) & 1u; c->zf = (__ah >> 6) & 1u; c->sf = (__ah >> 7) & 1u; }}"
            );
            return true;
        }
        Mnemonic::Lahf => {
            let _ = writeln!(
                out,
                "    w8_hi(&c->eax, (uint8_t)(c->cf | 2u | (c->pf << 2) | (c->zf << 6) | (c->sf << 7)));"
            );
            return true;
        }
        Mnemonic::Add | Mnemonic::Adc | Mnemonic::Sub | Mnemonic::Sbb | Mnemonic::Cmp => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let (Some(a), Some(b)) = (read_op(instr, 0, bits), read_op(instr, 1, bits)) else { return false };
            let mask = if bits == 8 { "0xFFu" } else if bits == 16 { "0xFFFFu" } else { "0xFFFFFFFFu" };
            if m == Mnemonic::Cmp {
                if live_flags == 0 {
                    return true;
                }
                if live_flags == FL_ZF {
                    let _ = writeln!(out, "    c->zf = (((uint32_t)({a}) & {mask}) == ((uint32_t)({b}) & {mask}));");
                    return true;
                }
            } else if live_flags == 0 {
                let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
                let expr = match m {
                    Mnemonic::Add => format!("(uint32_t)({a}) + (uint32_t)({b})"),
                    Mnemonic::Adc => format!("(uint32_t)({a}) + (uint32_t)({b}) + c->cf"),
                    Mnemonic::Sub => format!("(uint32_t)({a}) - (uint32_t)({b})"),
                    Mnemonic::Sbb => format!("(uint32_t)({a}) - (uint32_t)({b}) - c->cf"),
                    _ => unreachable!(),
                };
                let _ = writeln!(out, "    {{ uint32_t __r = ({expr}); {dst}; }}");
                return true;
            } else if live_flags == FL_ZF {
                let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
                let expr = match m {
                    Mnemonic::Add => format!("((uint32_t)({a}) + (uint32_t)({b})) & {mask}"),
                    Mnemonic::Adc => format!("((uint32_t)({a}) + (uint32_t)({b}) + c->cf) & {mask}"),
                    Mnemonic::Sub => format!("((uint32_t)({a}) - (uint32_t)({b})) & {mask}"),
                    Mnemonic::Sbb => format!("((uint32_t)({a}) - (uint32_t)({b}) - c->cf) & {mask}"),
                    _ => unreachable!(),
                };
                let _ = writeln!(out, "    {{ uint32_t __r = ({expr}); c->zf = (__r == 0); {dst}; }}");
                return true;
            }
            let need_pf = (live_flags & FL_PF) != 0;
            let (fn_name, cin) = match (m, bits, need_pf) {
                (Mnemonic::Add, 8, true) => ("alu_add8", "0"),
                (Mnemonic::Add, 16, true) => ("alu_add16", "0"),
                (Mnemonic::Add, 32, true) => ("alu_add32", "0"),
                (Mnemonic::Add, 8, false) => ("alu_add8_nopf", "0"),
                (Mnemonic::Add, 16, false) => ("alu_add16_nopf", "0"),
                (Mnemonic::Add, 32, false) => ("alu_add32_nopf", "0"),
                (Mnemonic::Adc, 8, true) => ("alu_add8", "c->cf"),
                (Mnemonic::Adc, 16, true) => ("alu_add16", "c->cf"),
                (Mnemonic::Adc, 32, true) => ("alu_add32", "c->cf"),
                (Mnemonic::Adc, 8, false) => ("alu_add8_nopf", "c->cf"),
                (Mnemonic::Adc, 16, false) => ("alu_add16_nopf", "c->cf"),
                (Mnemonic::Adc, 32, false) => ("alu_add32_nopf", "c->cf"),
                (Mnemonic::Sub | Mnemonic::Cmp, 8, true) => ("alu_sub8", "0"),
                (Mnemonic::Sub | Mnemonic::Cmp, 16, true) => ("alu_sub16", "0"),
                (Mnemonic::Sub | Mnemonic::Cmp, 32, true) => ("alu_sub32", "0"),
                (Mnemonic::Sub | Mnemonic::Cmp, 8, false) => ("alu_sub8_nopf", "0"),
                (Mnemonic::Sub | Mnemonic::Cmp, 16, false) => ("alu_sub16_nopf", "0"),
                (Mnemonic::Sub | Mnemonic::Cmp, 32, false) => ("alu_sub32_nopf", "0"),
                (Mnemonic::Sbb, 8, true) => ("alu_sub8", "c->cf"),
                (Mnemonic::Sbb, 16, true) => ("alu_sub16", "c->cf"),
                (Mnemonic::Sbb, 32, true) => ("alu_sub32", "c->cf"),
                (Mnemonic::Sbb, 8, false) => ("alu_sub8_nopf", "c->cf"),
                (Mnemonic::Sbb, 16, false) => ("alu_sub16_nopf", "c->cf"),
                (Mnemonic::Sbb, 32, false) => ("alu_sub32_nopf", "c->cf"),
                _ => return false,
            };
            if m == Mnemonic::Cmp {
                let _ = writeln!(out, "    (void){fn_name}(c, {a}, {b}, {cin});");
            } else {
                let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
                let _ = writeln!(out, "    {{ uint32_t __r = {fn_name}(c, {a}, {b}, {cin}); {dst}; }}");
            }
            return true;
        }
        Mnemonic::Inc | Mnemonic::Dec => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let Some(a) = read_op(instr, 0, bits) else { return false };
            let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
            let mask = if bits == 8 { "0xFFu" } else if bits == 16 { "0xFFFFu" } else { "0xFFFFFFFFu" };
            let live_no_cf = live_flags & !FL_CF;
            if live_no_cf == 0 {
                let op = if m == Mnemonic::Inc { "+" } else { "-" };
                let _ = writeln!(out, "    {{ uint32_t __r = (uint32_t)({a}) {op} 1u; {dst}; }}");
                return true;
            }
            if live_no_cf == FL_ZF {
                let op = if m == Mnemonic::Inc { "+" } else { "-" };
                let _ = writeln!(out, "    {{ uint32_t __r = ((uint32_t)({a}) {op} 1u) & {mask}; c->zf = (__r == 0); {dst}; }}");
                return true;
            }
            let need_pf = (live_flags & FL_PF) != 0;
            let fn_name = match (m, bits, need_pf) {
                (Mnemonic::Inc, 8, true) => "alu_add8",
                (Mnemonic::Inc, 16, true) => "alu_add16",
                (Mnemonic::Inc, 32, true) => "alu_add32",
                (Mnemonic::Inc, 8, false) => "alu_add8_nopf",
                (Mnemonic::Inc, 16, false) => "alu_add16_nopf",
                (Mnemonic::Inc, 32, false) => "alu_add32_nopf",
                (Mnemonic::Dec, 8, true) => "alu_sub8",
                (Mnemonic::Dec, 16, true) => "alu_sub16",
                (Mnemonic::Dec, 32, true) => "alu_sub32",
                (Mnemonic::Dec, 8, false) => "alu_sub8_nopf",
                (Mnemonic::Dec, 16, false) => "alu_sub16_nopf",
                (Mnemonic::Dec, 32, false) => "alu_sub32_nopf",
                _ => return false,
            };
            if (live_flags & FL_CF) != 0 {
                let _ = writeln!(out, "    {{ uint32_t __cf = c->cf; uint32_t __r = {fn_name}(c, {a}, 1, 0); c->cf = __cf; {dst}; }}");
            } else {
                let _ = writeln!(out, "    {{ uint32_t __r = {fn_name}(c, {a}, 1, 0); {dst}; }}");
            }
            return true;
        }
        Mnemonic::Neg => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let Some(a) = read_op(instr, 0, bits) else { return false };
            let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
            if live_flags == 0 {
                let _ = writeln!(out, "    {{ uint32_t __r = 0u - (uint32_t)({a}); {dst}; }}");
                return true;
            }
            let need_pf = (live_flags & FL_PF) != 0;
            let fn_name = match (bits, need_pf) {
                (8, true) => "alu_sub8",
                (16, true) => "alu_sub16",
                (32, true) => "alu_sub32",
                (8, false) => "alu_sub8_nopf",
                (16, false) => "alu_sub16_nopf",
                (32, false) => "alu_sub32_nopf",
                _ => return false,
            };
            let _ = writeln!(out, "    {{ uint32_t __r = {fn_name}(c, 0, {a}, 0); {dst}; }}");
            return true;
        }
        Mnemonic::Not => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let Some(a) = read_op(instr, 0, bits) else { return false };
            let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
            let _ = writeln!(out, "    {{ uint32_t __r = ~((uint32_t)({a})); {dst}; }}");
            return true;
        }
        Mnemonic::And | Mnemonic::Or | Mnemonic::Xor | Mnemonic::Test => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let (Some(a), Some(b)) = (read_op(instr, 0, bits), read_op(instr, 1, bits)) else { return false };
            let mask = if bits == 8 { "0xFFu" } else if bits == 16 { "0xFFFFu" } else { "0xFFFFFFFFu" };
            let op_sym = match m {
                Mnemonic::And | Mnemonic::Test => "&",
                Mnemonic::Or => "|",
                Mnemonic::Xor => "^",
                _ => unreachable!(),
            };
            if m == Mnemonic::Test {
                if live_flags == 0 {
                    return true;
                }
                if live_flags == FL_ZF {
                    let _ = writeln!(out, "    c->zf = (((({a}) & ({b})) & {mask}) == 0);");
                    return true;
                }
            } else if live_flags == 0 {
                let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
                let _ = writeln!(out, "    {{ uint32_t __r = ({a}) {op_sym} ({b}); {dst}; }}");
                return true;
            } else if live_flags == FL_ZF {
                let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
                let _ = writeln!(out, "    {{ uint32_t __r = (({a}) {op_sym} ({b})) & {mask}; c->zf = (__r == 0); {dst}; }}");
                return true;
            }
            let need_pf = (live_flags & FL_PF) != 0;
            let logic_fn = match (bits, need_pf) {
                (8, true) => "alu_logic8",
                (16, true) => "alu_logic16",
                (32, true) => "alu_logic32",
                (8, false) => "alu_logic8_nopf",
                (16, false) => "alu_logic16_nopf",
                (32, false) => "alu_logic32_nopf",
                _ => return false,
            };
            if m == Mnemonic::Test {
                let _ = writeln!(out, "    (void){logic_fn}(c, ({a}) {op_sym} ({b}));");
            } else {
                let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
                let _ = writeln!(out, "    {{ uint32_t __r = {logic_fn}(c, ({a}) {op_sym} ({b})); {dst}; }}");
            }
            return true;
        }
        Mnemonic::Shl | Mnemonic::Sal | Mnemonic::Shr | Mnemonic::Sar | Mnemonic::Rol | Mnemonic::Ror => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let (Some(a), Some(cnt)) = (read_op(instr, 0, bits), read_op(instr, 1, 8)) else { return false };
            let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
            let mask = if bits == 8 { "0xFFu" } else if bits == 16 { "0xFFFFu" } else { "0xFFFFFFFFu" };
            let s_cast = if bits == 8 { "(int8_t)" } else if bits == 16 { "(int16_t)" } else { "(int32_t)" };
            let need_cf = (live_flags & FL_CF) != 0;
            let need_zf = (live_flags & FL_ZF) != 0;
            let need_sf = (live_flags & FL_SF) != 0;
            let need_pf = (live_flags & FL_PF) != 0;

            /* Fast path: constant shift with no live flags */
            if live_flags == 0 {
                if let Some(imm) = instr_imm_u32(instr, 1) {
                    let n = imm & 31;
                    if n == 0 {
                        return true;
                    }
                    match m {
                        Mnemonic::Shl | Mnemonic::Sal => {
                            if n < bits {
                                let _ = writeln!(out, "    {{ uint32_t __r = ((uint32_t)({a}) << {n}u) & {mask}; {dst}; }}");
                            } else {
                                let _ = writeln!(out, "    {{ uint32_t __r = 0u; {dst}; }}");
                            }
                            return true;
                        }
                        Mnemonic::Shr => {
                            if n < bits {
                                let _ = writeln!(out, "    {{ uint32_t __r = (((uint32_t)({a}) & {mask}) >> {n}u); {dst}; }}");
                            } else {
                                let _ = writeln!(out, "    {{ uint32_t __r = 0u; {dst}; }}");
                            }
                            return true;
                        }
                        Mnemonic::Sar => {
                            let sn = if n >= bits { bits - 1 } else { n };
                            let _ = writeln!(out, "    {{ uint32_t __r = ((uint32_t)({s_cast}({a}) >> {sn}u)) & {mask}; {dst}; }}");
                            return true;
                        }
                        _ => {}
                    }
                }
            }

            let mut fl_zsp = String::new();
            if need_zf { fl_zsp.push_str(" c->zf = (__r == 0);"); }
            if need_sf { let _ = write!(fl_zsp, " c->sf = (__r >> ({bits}u - 1u)) & 1u;"); }
            if need_pf { fl_zsp.push_str(" c->pf = calc_pf((uint8_t)__r);"); }

            let shift_body = match m {
                Mnemonic::Shl | Mnemonic::Sal => {
                    let fl_cf = if need_cf { format!(" c->cf = (__n <= {bits}u) ? ((__a >> ({bits}u - __n)) & 1u) : 0u;") } else { String::new() };
                    format!(
                        "uint32_t __a = ({a}) & {mask}; uint32_t __n = ({cnt}) & 31u; uint32_t __r = __a; if (__n) {{ __r = (__n < {bits}u) ? ((__a << __n) & {mask}) : 0u;{fl_cf}{fl_zsp} }}"
                    )
                }
                Mnemonic::Shr => {
                    let fl_cf = if need_cf { format!(" c->cf = (__n <= {bits}u) ? ((__a >> (__n - 1u)) & 1u) : 0u;") } else { String::new() };
                    format!(
                        "uint32_t __a = ({a}) & {mask}; uint32_t __n = ({cnt}) & 31u; uint32_t __r = __a; if (__n) {{ __r = (__n < {bits}u) ? (__a >> __n) : 0u;{fl_cf}{fl_zsp} }}"
                    )
                }
                Mnemonic::Sar => {
                    let fl_cf = if need_cf { " c->cf = ((uint32_t)(__sa >> (__sn - 1u))) & 1u;" } else { "" };
                    format!(
                        "uint32_t __a = ({a}) & {mask}; uint32_t __n = ({cnt}) & 31u; uint32_t __r = __a; if (__n) {{ int32_t __sa = {s_cast}__a; uint32_t __sn = (__n >= {bits}u) ? ({bits}u - 1u) : __n; __r = ((uint32_t)(__sa >> __sn)) & {mask};{fl_cf}{fl_zsp} }}"
                    )
                }
                Mnemonic::Rol => {
                    let fl_cf = if need_cf { " if (__n) c->cf = __r & 1u;" } else { "" };
                    format!(
                        "uint32_t __a = ({a}) & {mask}; uint32_t __n = (({cnt}) & 31u) % {bits}u; uint32_t __r = __n ? (((__a << __n) | (__a >> ({bits}u - __n))) & {mask}) : __a;{fl_cf}"
                    )
                }
                Mnemonic::Ror => {
                    let fl_cf = if need_cf { format!(" if (__n) c->cf = (__r >> ({bits}u - 1u)) & 1u;") } else { String::new() };
                    format!(
                        "uint32_t __a = ({a}) & {mask}; uint32_t __n = (({cnt}) & 31u) % {bits}u; uint32_t __r = __n ? (((__a >> __n) | (__a << ({bits}u - __n))) & {mask}) : __a;{fl_cf}"
                    )
                }
                _ => unreachable!(),
            };
            let _ = writeln!(out, "    {{ {shift_body} {dst}; }}");
            return true;
        }
        Mnemonic::Shld | Mnemonic::Shrd => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            if bits != 16 && bits != 32 {
                return false;
            }
            let (Some(a), Some(b), Some(cnt)) = (
                read_op(instr, 0, bits),
                read_op(instr, 1, bits),
                read_op(instr, 2, 8),
            ) else {
                return false;
            };
            let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
            let mask = if bits == 16 { "0xFFFFu" } else { "0xFFFFFFFFu" };
            let body = if m == Mnemonic::Shld {
                format!(
                    "uint32_t __a = ({a}) & {mask}; uint32_t __b = ({b}) & {mask}; uint32_t __n = ({cnt}) & 31u; uint32_t __r = __a; if (__n && __n < {bits}u) {{ c->cf = (__a >> ({bits}u - __n)) & 1u; __r = ((__a << __n) | (__b >> ({bits}u - __n))) & {mask}; c->zf = (__r == 0); c->sf = (__r >> ({bits}u - 1u)) & 1u; c->pf = calc_pf((uint8_t)__r); }}"
                )
            } else {
                format!(
                    "uint32_t __a = ({a}) & {mask}; uint32_t __b = ({b}) & {mask}; uint32_t __n = ({cnt}) & 31u; uint32_t __r = __a; if (__n && __n < {bits}u) {{ c->cf = (__a >> (__n - 1u)) & 1u; __r = ((__a >> __n) | (__b << ({bits}u - __n))) & {mask}; c->zf = (__r == 0); c->sf = (__r >> ({bits}u - 1u)) & 1u; c->pf = calc_pf((uint8_t)__r); }}"
                )
            };
            let _ = writeln!(out, "    {{ {body} {dst}; }}");
            return true;
        }
        Mnemonic::Bt | Mnemonic::Bts | Mnemonic::Btr | Mnemonic::Btc => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let (Some(a), Some(bit)) = (read_op(instr, 0, bits), read_op(instr, 1, bits)) else { return false };
            let bmask = if bits == 16 { 15u32 } else { 31u32 };
            if m == Mnemonic::Bt {
                let _ = writeln!(out, "    c->cf = ((uint32_t)({a}) >> ((uint32_t)({bit}) & {bmask}u)) & 1u;");
                return true;
            }
            let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
            let op = match m {
                Mnemonic::Bts => "__a | (1u << __b)",
                Mnemonic::Btr => "__a & ~(1u << __b)",
                Mnemonic::Btc => "__a ^ (1u << __b)",
                _ => unreachable!(),
            };
            let _ = writeln!(
                out,
                "    {{ uint32_t __a = (uint32_t)({a}); uint32_t __b = (uint32_t)({bit}) & {bmask}u; c->cf = (__a >> __b) & 1u; uint32_t __r = {op}; {dst}; }}"
            );
            return true;
        }
        Mnemonic::Bsr | Mnemonic::Bsf => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let Some(src) = read_op(instr, 1, bits) else { return false };
            let Some(dst) = write_op(instr, 0, bits, "__idx") else { return false };
            let mask = if bits == 16 { "0xFFFFu" } else { "0xFFFFFFFFu" };
            let expr = if m == Mnemonic::Bsr {
                "31u - (uint32_t)__builtin_clz(__v)"
            } else {
                "(uint32_t)__builtin_ctz(__v)"
            };
            let _ = writeln!(
                out,
                "    {{ uint32_t __v = (uint32_t)({src}) & {mask}; c->zf = (__v == 0); if (__v) {{ uint32_t __idx = {expr}; {dst}; }} }}"
            );
            return true;
        }
        Mnemonic::Imul => {
            let cnt = instr.op_count();
            let Some(bits) = op_bits(instr, 0) else { return false };
            let need_cfof = (live_flags & (FL_CF | FL_OF)) != 0;
            if cnt == 1 {
                let Some(a) = read_op(instr, 0, bits) else { return false };
                match bits {
                    32 => {
                        let fl = if need_cfof { " c->cf = c->of = (__p != (int64_t)(int32_t)c->eax);" } else { "" };
                        let _ = writeln!(out, "    {{ int64_t __p = (int64_t)(int32_t)c->eax * (int64_t)(int32_t)({a}); c->eax = (uint32_t)__p; c->edx = (uint32_t)((uint64_t)__p >> 32);{fl} }}");
                        return true;
                    }
                    16 => {
                        let fl = if need_cfof { " c->cf = c->of = (__p != (int32_t)(int16_t)r16(c->eax));" } else { "" };
                        let _ = writeln!(out, "    {{ int32_t __p = (int32_t)(int16_t)r16(c->eax) * (int32_t)(int16_t)({a}); w16(&c->eax, (uint16_t)__p); w16(&c->edx, (uint16_t)((uint32_t)__p >> 16));{fl} }}");
                        return true;
                    }
                    8 => {
                        let fl = if need_cfof { " c->cf = c->of = (__p != (int16_t)(int8_t)r8_lo(c->eax));" } else { "" };
                        let _ = writeln!(out, "    {{ int16_t __p = (int16_t)(int8_t)r8_lo(c->eax) * (int16_t)(int8_t)({a}); w16(&c->eax, (uint16_t)__p);{fl} }}");
                        return true;
                    }
                    _ => return false,
                }
            } else if cnt == 2 || cnt == 3 {
                let (lhs_idx, rhs_idx) = if cnt == 2 { (0, 1) } else { (1, 2) };
                let (Some(a), Some(b)) = (read_op(instr, lhs_idx, bits), read_op(instr, rhs_idx, bits)) else { return false };
                let Some(dst) = write_op(instr, 0, bits, "__r") else { return false };
                if bits == 32 {
                    if need_cfof {
                        let _ = writeln!(out, "    {{ int64_t __p = (int64_t)(int32_t)({a}) * (int64_t)(int32_t)({b}); uint32_t __r = (uint32_t)__p; c->cf = c->of = (__p != (int64_t)(int32_t)__r); {dst}; }}");
                    } else {
                        let _ = writeln!(out, "    {{ uint32_t __r = (uint32_t)((int32_t)({a}) * (int32_t)({b})); {dst}; }}");
                    }
                    return true;
                } else if bits == 16 {
                    if need_cfof {
                        let _ = writeln!(out, "    {{ int32_t __p = (int32_t)(int16_t)({a}) * (int32_t)(int16_t)({b}); uint16_t __r = (uint16_t)__p; c->cf = c->of = (__p != (int32_t)(int16_t)__r); {dst}; }}");
                    } else {
                        let _ = writeln!(out, "    {{ uint16_t __r = (uint16_t)((int16_t)({a}) * (int16_t)({b})); {dst}; }}");
                    }
                    return true;
                }
            }
            return false;
        }
        Mnemonic::Mul => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let Some(a) = read_op(instr, 0, bits) else { return false };
            let need_cfof = (live_flags & (FL_CF | FL_OF)) != 0;
            match bits {
                32 => {
                    let fl = if need_cfof { " c->cf = c->of = (c->edx != 0);" } else { "" };
                    let _ = writeln!(out, "    {{ uint64_t __p = (uint64_t)c->eax * (uint64_t)({a}); c->eax = (uint32_t)__p; c->edx = (uint32_t)(__p >> 32);{fl} }}");
                    return true;
                }
                16 => {
                    let fl = if need_cfof { " c->cf = c->of = (r16(c->edx) != 0);" } else { "" };
                    let _ = writeln!(out, "    {{ uint32_t __p = (uint32_t)r16(c->eax) * (uint32_t)({a}); w16(&c->eax, (uint16_t)__p); w16(&c->edx, (uint16_t)(__p >> 16));{fl} }}");
                    return true;
                }
                8 => {
                    let fl = if need_cfof { " c->cf = c->of = (r8_hi(c->eax) != 0);" } else { "" };
                    let _ = writeln!(out, "    {{ uint16_t __p = (uint16_t)r8_lo(c->eax) * (uint16_t)({a}); w16(&c->eax, __p);{fl} }}");
                    return true;
                }
                _ => return false,
            }
        }
        Mnemonic::Idiv | Mnemonic::Div => {
            let Some(bits) = op_bits(instr, 0) else { return false };
            let Some(d) = read_op(instr, 0, bits) else { return false };
            if bits == 32 {
                if m == Mnemonic::Idiv {
                    let _ = writeln!(out, "    {{ int32_t __d = (int32_t)({d}); if (__d != 0) {{ int64_t __n = ((int64_t)(int32_t)c->edx << 32) | c->eax; c->eax = (uint32_t)(__n / __d); c->edx = (uint32_t)(__n % __d); }} }}");
                } else {
                    let _ = writeln!(out, "    {{ uint32_t __d = (uint32_t)({d}); if (__d != 0) {{ uint64_t __n = ((uint64_t)c->edx << 32) | c->eax; c->eax = (uint32_t)(__n / __d); c->edx = (uint32_t)(__n % __d); }} }}");
                }
                return true;
            } else if bits == 16 {
                if m == Mnemonic::Idiv {
                    let _ = writeln!(out, "    {{ int16_t __d = (int16_t)({d}); if (__d != 0) {{ int32_t __n = ((int32_t)(int16_t)r16(c->edx) << 16) | r16(c->eax); w16(&c->eax, (uint16_t)(__n / __d)); w16(&c->edx, (uint16_t)(__n % __d)); }} }}");
                } else {
                    let _ = writeln!(out, "    {{ uint16_t __d = (uint16_t)({d}); if (__d != 0) {{ uint32_t __n = ((uint32_t)r16(c->edx) << 16) | r16(c->eax); w16(&c->eax, (uint16_t)(__n / __d)); w16(&c->edx, (uint16_t)(__n % __d)); }} }}");
                }
                return true;
            } else if bits == 8 {
                if m == Mnemonic::Idiv {
                    let _ = writeln!(out, "    {{ int8_t __d = (int8_t)({d}); if (__d != 0) {{ int16_t __n = (int16_t)r16(c->eax); w8_lo(&c->eax, (uint8_t)(__n / __d)); w8_hi(&c->eax, (uint8_t)(__n % __d)); }} }}");
                } else {
                    let _ = writeln!(out, "    {{ uint8_t __d = (uint8_t)({d}); if (__d != 0) {{ uint16_t __n = r16(c->eax); w8_lo(&c->eax, (uint8_t)(__n / __d)); w8_hi(&c->eax, (uint8_t)(__n % __d)); }} }}");
                }
                return true;
            }
            return false;
        }
        Mnemonic::Seto | Mnemonic::Setno | Mnemonic::Setb | Mnemonic::Setae
        | Mnemonic::Sete | Mnemonic::Setne | Mnemonic::Setbe | Mnemonic::Seta
        | Mnemonic::Sets | Mnemonic::Setns | Mnemonic::Setp | Mnemonic::Setnp
        | Mnemonic::Setl | Mnemonic::Setge | Mnemonic::Setle | Mnemonic::Setg => {
            let cond = cond_expr(m).unwrap();
            let Some(dst) = write_op(instr, 0, 8, &format!("({cond}) ? 1u : 0u")) else { return false };
            let _ = writeln!(out, "    {dst};");
            return true;
        }
        Mnemonic::Cmovo | Mnemonic::Cmovno | Mnemonic::Cmovb | Mnemonic::Cmovae
        | Mnemonic::Cmove | Mnemonic::Cmovne | Mnemonic::Cmovbe | Mnemonic::Cmova
        | Mnemonic::Cmovs | Mnemonic::Cmovns | Mnemonic::Cmovp | Mnemonic::Cmovnp
        | Mnemonic::Cmovl | Mnemonic::Cmovge | Mnemonic::Cmovle | Mnemonic::Cmovg => {
            let cond = cond_expr(m).unwrap();
            let Some(bits) = op_bits(instr, 0) else { return false };
            let Some(src) = read_op(instr, 1, bits) else { return false };
            let Some(dst) = write_op(instr, 0, bits, &src) else { return false };
            let _ = writeln!(out, "    if ({cond}) {{ {dst}; }}");
            return true;
        }
        Mnemonic::Jmp => {
            if matches!(instr.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16) {
                let target = instr.near_branch32();
                if target >= func.start_va && target < func.end_va && valid_ips.contains(&target) {
                    let _ = writeln!(out, "    goto L_{target:08x};");
                } else if known_funcs.contains(&target) {
                    let _ = writeln!(out, "    sub_{target:08x}(c); return;");
                } else {
                    let _ = writeln!(out, "    recomp_call_indirect(c, 0x{target:08x}u); return;");
                }
                return true;
            }
            if let Some(target_expr) = read_op(instr, 0, 32) {
                let ip = instr.ip() as u32;
                if let Some(cases) = jump_tables.get(&ip) {
                    let _ = writeln!(out, "    {{ uint32_t __t = {target_expr}; switch (__t) {{");
                    for &t in cases {
                        if valid_ips.contains(&t) {
                            let _ = writeln!(out, "        case 0x{t:08x}u: goto L_{t:08x};");
                        }
                    }
                    let _ = writeln!(out, "        default: recomp_call_indirect(c, __t); return;");
                    let _ = writeln!(out, "    }} }}");
                } else {
                    let _ = writeln!(out, "    recomp_call_indirect(c, {target_expr}); return;");
                }
                return true;
            }
            return false;
        }
        Mnemonic::Jo | Mnemonic::Jno | Mnemonic::Jb | Mnemonic::Jae
        | Mnemonic::Je | Mnemonic::Jne | Mnemonic::Jbe | Mnemonic::Ja
        | Mnemonic::Js | Mnemonic::Jns | Mnemonic::Jp | Mnemonic::Jnp
        | Mnemonic::Jl | Mnemonic::Jge | Mnemonic::Jle | Mnemonic::Jg => {
            let cond = cond_expr(m).unwrap();
            let target = instr.near_branch32();
            if target >= func.start_va && target < func.end_va && valid_ips.contains(&target) {
                let _ = writeln!(out, "    if ({cond}) goto L_{target:08x};");
            } else if known_funcs.contains(&target) {
                let _ = writeln!(out, "    if ({cond}) {{ sub_{target:08x}(c); return; }}");
            } else {
                let _ = writeln!(out, "    if ({cond}) {{ recomp_call_indirect(c, 0x{target:08x}u); return; }}");
            }
            return true;
        }
        Mnemonic::Jecxz | Mnemonic::Jcxz => {
            let target = instr.near_branch32();
            let cond = if m == Mnemonic::Jcxz { "r16(c->ecx) == 0" } else { "c->ecx == 0" };
            if target >= func.start_va && target < func.end_va && valid_ips.contains(&target) {
                let _ = writeln!(out, "    if ({cond}) goto L_{target:08x};");
            } else {
                let _ = writeln!(out, "    if ({cond}) {{ recomp_call_indirect(c, 0x{target:08x}u); return; }}");
            }
            return true;
        }
        Mnemonic::Loop | Mnemonic::Loope | Mnemonic::Loopne => {
            let target = instr.near_branch32();
            let extra = match m {
                Mnemonic::Loope => " && c->zf",
                Mnemonic::Loopne => " && !c->zf",
                _ => "",
            };
            if target >= func.start_va && target < func.end_va && valid_ips.contains(&target) {
                let _ = writeln!(out, "    if (--c->ecx != 0{extra}) goto L_{target:08x};");
            } else {
                let _ = writeln!(out, "    if (--c->ecx != 0{extra}) {{ recomp_call_indirect(c, 0x{target:08x}u); return; }}");
            }
            return true;
        }
        Mnemonic::Call => {
            let ret_ip = instr.next_ip() as u32;
            if matches!(instr.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16) {
                let target = instr.near_branch32();
                if known_funcs.contains(&target) {
                    let _ = writeln!(out, "    cpu_push32(c, 0x{ret_ip:08x}u); sub_{target:08x}(c);");
                } else {
                    let _ = writeln!(out, "    cpu_push32(c, 0x{ret_ip:08x}u); recomp_call_indirect(c, 0x{target:08x}u);");
                }
                return true;
            }
            if let Some(target_expr) = read_op(instr, 0, 32) {
                let _ = writeln!(out, "    {{ uint32_t __t = {target_expr}; cpu_push32(c, 0x{ret_ip:08x}u); recomp_call_indirect(c, __t); }}");
                return true;
            }
            return false;
        }
        Mnemonic::Ret => {
            if instr.op_count() == 1 && instr.op0_kind() == OpKind::Immediate16 {
                let imm = instr.immediate16();
                let _ = writeln!(out, "    c->eip = cpu_pop32(c); c->esp += {imm}u; return;");
            } else {
                let _ = writeln!(out, "    c->eip = cpu_pop32(c); return;");
            }
            return true;
        }
        Mnemonic::Movsb | Mnemonic::Movsw | Mnemonic::Movsd => {
            let (sz, rfn, wfn) = match m {
                Mnemonic::Movsb => (1u32, "mem_r8", "mem_w8"),
                Mnemonic::Movsw => (2u32, "mem_r16", "mem_w16"),
                _ => (4u32, "mem_r32", "mem_w32"),
            };
            let step = format!("{wfn}(c, c->edi, {rfn}(c, c->esi)); int32_t __d = c->df ? -{sz} : {sz}; c->esi += __d; c->edi += __d;");
            if instr.has_rep_prefix() {
                let _ = writeln!(out, "    while (c->ecx != 0) {{ {step} c->ecx--; }}");
            } else {
                let _ = writeln!(out, "    {{ {step} }}");
            }
            return true;
        }
        Mnemonic::Stosb | Mnemonic::Stosw | Mnemonic::Stosd => {
            let (sz, val, wfn) = match m {
                Mnemonic::Stosb => (1u32, "r8_lo(c->eax)", "mem_w8"),
                Mnemonic::Stosw => (2u32, "r16(c->eax)", "mem_w16"),
                _ => (4u32, "c->eax", "mem_w32"),
            };
            let step = format!("{wfn}(c, c->edi, {val}); c->edi += c->df ? -{sz} : {sz};");
            if instr.has_rep_prefix() {
                let _ = writeln!(out, "    while (c->ecx != 0) {{ {step} c->ecx--; }}");
            } else {
                let _ = writeln!(out, "    {{ {step} }}");
            }
            return true;
        }
        Mnemonic::Scasb | Mnemonic::Scasd => {
            let (sz, rfn, subfn, lhs) = if m == Mnemonic::Scasb {
                (1u32, "mem_r8", "alu_sub8", "r8_lo(c->eax)")
            } else {
                (4u32, "mem_r32", "alu_sub32", "c->eax")
            };
            let step = format!("(void){subfn}(c, {lhs}, {rfn}(c, c->edi), 0); c->edi += c->df ? -{sz} : {sz};");
            if instr.has_repe_prefix() {
                let _ = writeln!(out, "    while (c->ecx != 0) {{ {step} c->ecx--; if (!c->zf) break; }}");
            } else if instr.has_repne_prefix() {
                let _ = writeln!(out, "    while (c->ecx != 0) {{ {step} c->ecx--; if (c->zf) break; }}");
            } else {
                let _ = writeln!(out, "    {{ {step} }}");
            }
            return true;
        }
        Mnemonic::Cmpsb | Mnemonic::Cmpsd => {
            let (sz, rfn, subfn) = if m == Mnemonic::Cmpsb {
                (1u32, "mem_r8", "alu_sub8")
            } else {
                (4u32, "mem_r32", "alu_sub32")
            };
            let step = format!("(void){subfn}(c, {rfn}(c, c->esi), {rfn}(c, c->edi), 0); int32_t __d = c->df ? -{sz} : {sz}; c->esi += __d; c->edi += __d;");
            if instr.has_repe_prefix() {
                let _ = writeln!(out, "    while (c->ecx != 0) {{ {step} c->ecx--; if (!c->zf) break; }}");
            } else if instr.has_repne_prefix() {
                let _ = writeln!(out, "    while (c->ecx != 0) {{ {step} c->ecx--; if (c->zf) break; }}");
            } else {
                let _ = writeln!(out, "    {{ {step} }}");
            }
            return true;
        }
        /* x87 FPU core instructions */
        Mnemonic::Fldz => { let _ = writeln!(out, "    fpu_push(c, 0.0);"); return true; }
        Mnemonic::Fld1 => { let _ = writeln!(out, "    fpu_push(c, 1.0);"); return true; }
        Mnemonic::Fldpi => { let _ = writeln!(out, "    fpu_push(c, 3.14159265358979323846);"); return true; }
        Mnemonic::Fld => {
            if instr.op0_kind() == OpKind::Register
                && let Some(i) = fpu_reg_idx(instr.op0_register())
            {
                let _ = writeln!(out, "    {{ double __v = *fpu_st(c, {i}); fpu_push(c, __v); }}");
                return true;
            }
            if let Some(ea) = mem_ea(instr) {
                let sz = instr.memory_size().size();
                if sz == 4 {
                    let _ = writeln!(out, "    fpu_push(c, (double)mem_rf32(c, {ea}));");
                    return true;
                } else if sz == 8 {
                    let _ = writeln!(out, "    fpu_push(c, mem_rf64(c, {ea}));");
                    return true;
                }
            }
            return false;
        }
        Mnemonic::Fild => {
            if let Some(ea) = mem_ea(instr) {
                let sz = instr.memory_size().size();
                let expr = match sz {
                    2 => format!("(double)(int16_t)mem_r16(c, {ea})"),
                    4 => format!("(double)(int32_t)mem_r32(c, {ea})"),
                    8 => format!("(double)(int64_t)mem_r64(c, {ea})"),
                    _ => return false,
                };
                let _ = writeln!(out, "    fpu_push(c, {expr});");
                return true;
            }
            return false;
        }
        Mnemonic::Fst | Mnemonic::Fstp => {
            let pop = m == Mnemonic::Fstp;
            if instr.op0_kind() == OpKind::Register
                && let Some(i) = fpu_reg_idx(instr.op0_register())
            {
                let _ = writeln!(out, "    *fpu_st(c, {i}) = *fpu_st(c, 0);{}", if pop { " (void)fpu_pop(c);" } else { "" });
                return true;
            }
            if let Some(ea) = mem_ea(instr) {
                let sz = instr.memory_size().size();
                let v = if pop { "fpu_pop(c)" } else { "*fpu_st(c, 0)" };
                if sz == 4 {
                    let _ = writeln!(out, "    mem_wf32(c, {ea}, (float)({v}));");
                    return true;
                } else if sz == 8 {
                    let _ = writeln!(out, "    mem_wf64(c, {ea}, {v});");
                    return true;
                }
            }
            return false;
        }
        Mnemonic::Fist | Mnemonic::Fistp => {
            let pop = m == Mnemonic::Fistp;
            if let Some(ea) = mem_ea(instr) {
                let sz = instr.memory_size().size();
                let v = if pop { "fpu_pop(c)" } else { "*fpu_st(c, 0)" };
                match sz {
                    2 => { let _ = writeln!(out, "    mem_w16(c, {ea}, (uint16_t)(int16_t)fpu_to_int(c, {v}));"); return true; }
                    4 => { let _ = writeln!(out, "    mem_w32(c, {ea}, (uint32_t)(int32_t)fpu_to_int(c, {v}));"); return true; }
                    8 => { let _ = writeln!(out, "    mem_w64(c, {ea}, (uint64_t)(int64_t)fpu_to_int(c, {v}));"); return true; }
                    _ => return false,
                }
            }
            return false;
        }
        Mnemonic::Fadd | Mnemonic::Faddp | Mnemonic::Fsub | Mnemonic::Fsubp
        | Mnemonic::Fsubr | Mnemonic::Fsubrp | Mnemonic::Fmul | Mnemonic::Fmulp
        | Mnemonic::Fdiv | Mnemonic::Fdivp | Mnemonic::Fdivr | Mnemonic::Fdivrp => {
            let pop = matches!(
                m,
                Mnemonic::Faddp | Mnemonic::Fsubp | Mnemonic::Fsubrp | Mnemonic::Fmulp | Mnemonic::Fdivp | Mnemonic::Fdivrp
            );
            let rev = matches!(m, Mnemonic::Fsubr | Mnemonic::Fsubrp | Mnemonic::Fdivr | Mnemonic::Fdivrp);
            let op = match m {
                Mnemonic::Fadd | Mnemonic::Faddp => "+",
                Mnemonic::Fsub | Mnemonic::Fsubp | Mnemonic::Fsubr | Mnemonic::Fsubrp => "-",
                Mnemonic::Fmul | Mnemonic::Fmulp => "*",
                _ => "/",
            };
            if instr.op_count() == 0 {
                let expr = if rev { format!("*fpu_st(c, 0) {op} *fpu_st(c, 1)") } else { format!("*fpu_st(c, 1) {op} *fpu_st(c, 0)") };
                let _ = writeln!(out, "    *fpu_st(c, 1) = {expr};{}", if pop { " (void)fpu_pop(c);" } else { "" });
                return true;
            }
            if instr.op0_kind() == OpKind::Memory
                && let Some(ea) = mem_ea(instr)
            {
                let sz = instr.memory_size().size();
                let mem_v = if sz == 4 { format!("(double)mem_rf32(c, {ea})") } else if sz == 8 { format!("mem_rf64(c, {ea})") } else { return false };
                let expr = if rev { format!("({mem_v}) {op} *fpu_st(c, 0)") } else { format!("*fpu_st(c, 0) {op} ({mem_v})") };
                let _ = writeln!(out, "    *fpu_st(c, 0) = {expr};");
                return true;
            }
            if instr.op_count() == 2
                && let (Some(d), Some(s)) = (fpu_reg_idx(instr.op0_register()), fpu_reg_idx(instr.op1_register()))
            {
                let expr = if rev { format!("*fpu_st(c, {s}) {op} *fpu_st(c, {d})") } else { format!("*fpu_st(c, {d}) {op} *fpu_st(c, {s})") };
                let _ = writeln!(out, "    *fpu_st(c, {d}) = {expr};{}", if pop { " (void)fpu_pop(c);" } else { "" });
                return true;
            }
            return false;
        }
        Mnemonic::Fcom | Mnemonic::Fcomp | Mnemonic::Fcompp
        | Mnemonic::Fucom | Mnemonic::Fucomp | Mnemonic::Fucompp => {
            let pops = match m {
                Mnemonic::Fcompp | Mnemonic::Fucompp => 2,
                Mnemonic::Fcomp | Mnemonic::Fucomp => 1,
                _ => 0,
            };
            let rhs = if instr.op_count() == 0 {
                "*fpu_st(c, 1)".to_string()
            } else if instr.op_count() == 2 && instr.op1_kind() == OpKind::Register
                && let Some(i) = fpu_reg_idx(instr.op1_register())
            {
                format!("*fpu_st(c, {i})")
            } else if instr.op0_kind() == OpKind::Register
                && let Some(i) = fpu_reg_idx(instr.op0_register())
            {
                format!("*fpu_st(c, {i})")
            } else if let Some(ea) = mem_ea(instr) {
                let sz = instr.memory_size().size();
                if sz == 4 { format!("(double)mem_rf32(c, {ea})") } else if sz == 8 { format!("mem_rf64(c, {ea})") } else { return false }
            } else {
                return false;
            };
            let _ = write!(out, "    fpu_set_cmp(c, *fpu_st(c, 0), {rhs});");
            for _ in 0..pops {
                let _ = write!(out, " (void)fpu_pop(c);");
            }
            let _ = writeln!(out);
            return true;
        }
        Mnemonic::Fchs => { let _ = writeln!(out, "    *fpu_st(c, 0) = -(*fpu_st(c, 0));"); return true; }
        Mnemonic::Fabs => { let _ = writeln!(out, "    *fpu_st(c, 0) = fabs(*fpu_st(c, 0));"); return true; }
        Mnemonic::Fsqrt => { let _ = writeln!(out, "    *fpu_st(c, 0) = sqrt(*fpu_st(c, 0));"); return true; }
        Mnemonic::Fsin => { let _ = writeln!(out, "    *fpu_st(c, 0) = sin(*fpu_st(c, 0));"); return true; }
        Mnemonic::Fcos => { let _ = writeln!(out, "    *fpu_st(c, 0) = cos(*fpu_st(c, 0));"); return true; }
        Mnemonic::Fxch => {
            let i = if instr.op_count() == 2 {
                fpu_reg_idx(instr.op1_register()).unwrap_or(1)
            } else if instr.op_count() == 1 {
                fpu_reg_idx(instr.op0_register()).unwrap_or(1)
            } else {
                1
            };
            let _ = writeln!(out, "    {{ double __t = *fpu_st(c, 0); *fpu_st(c, 0) = *fpu_st(c, {i}); *fpu_st(c, {i}) = __t; }}");
            return true;
        }
        Mnemonic::Fnstsw | Mnemonic::Fstsw => {
            let Some(dst) = write_op(instr, 0, 16, "c->fpu_sw") else { return false };
            let _ = writeln!(out, "    {dst};");
            return true;
        }
        Mnemonic::Fnstcw | Mnemonic::Fstcw => {
            let Some(dst) = write_op(instr, 0, 16, "c->fpu_cw") else { return false };
            let _ = writeln!(out, "    {dst};");
            return true;
        }
        Mnemonic::Fldcw => {
            let Some(src) = read_op(instr, 0, 16) else { return false };
            let _ = writeln!(out, "    c->fpu_cw = (uint16_t)({src});");
            return true;
        }
        Mnemonic::Ffree | Mnemonic::Fnclex | Mnemonic::Fclex | Mnemonic::Fninit | Mnemonic::Finit
        | Mnemonic::Fnsave | Mnemonic::Fsave | Mnemonic::Frstor => {
            if matches!(m, Mnemonic::Fninit | Mnemonic::Finit) {
                let _ = writeln!(out, "    c->fpu_top = 0; c->fpu_sw = 0; c->fpu_cw = 0x037Fu;");
            } else if matches!(m, Mnemonic::Fnclex | Mnemonic::Fclex) {
                let _ = writeln!(out, "    c->fpu_sw &= (uint16_t)~0x80FFu;");
            } else {
                let _ = writeln!(out, "    /* fpu state op */");
            }
            return true;
        }
        Mnemonic::Fiadd | Mnemonic::Fisub | Mnemonic::Fisubr | Mnemonic::Fimul
        | Mnemonic::Fidiv | Mnemonic::Fidivr => {
            if let Some(ea) = mem_ea(instr) {
                let sz = instr.memory_size().size();
                let rhs = match sz {
                    2 => format!("(double)(int16_t)mem_r16(c, {ea})"),
                    4 => format!("(double)(int32_t)mem_r32(c, {ea})"),
                    _ => return false,
                };
                let expr = match m {
                    Mnemonic::Fiadd => format!("*fpu_st(c, 0) + ({rhs})"),
                    Mnemonic::Fisub => format!("*fpu_st(c, 0) - ({rhs})"),
                    Mnemonic::Fisubr => format!("({rhs}) - *fpu_st(c, 0)"),
                    Mnemonic::Fimul => format!("*fpu_st(c, 0) * ({rhs})"),
                    Mnemonic::Fidiv => format!("*fpu_st(c, 0) / ({rhs})"),
                    Mnemonic::Fidivr => format!("({rhs}) / *fpu_st(c, 0)"),
                    _ => unreachable!(),
                };
                let _ = writeln!(out, "    *fpu_st(c, 0) = {expr};");
                return true;
            }
            return false;
        }
        Mnemonic::Ficom | Mnemonic::Ficomp => {
            if let Some(ea) = mem_ea(instr) {
                let sz = instr.memory_size().size();
                let rhs = match sz {
                    2 => format!("(double)(int16_t)mem_r16(c, {ea})"),
                    4 => format!("(double)(int32_t)mem_r32(c, {ea})"),
                    _ => return false,
                };
                let _ = writeln!(
                    out,
                    "    fpu_set_cmp(c, *fpu_st(c, 0), {rhs});{}",
                    if m == Mnemonic::Ficomp { " (void)fpu_pop(c);" } else { "" }
                );
                return true;
            }
            return false;
        }
        Mnemonic::Frndint => {
            let _ = writeln!(out, "    *fpu_st(c, 0) = fpu_round(c, *fpu_st(c, 0));");
            return true;
        }
        Mnemonic::Fptan => {
            let _ = writeln!(out, "    *fpu_st(c, 0) = tan(*fpu_st(c, 0)); fpu_push(c, 1.0);");
            return true;
        }
        Mnemonic::Fpatan => {
            let _ = writeln!(out, "    {{ double __x = fpu_pop(c); *fpu_st(c, 0) = atan2(*fpu_st(c, 0), __x); }}");
            return true;
        }
        Mnemonic::Fscale => {
            let _ = writeln!(out, "    *fpu_st(c, 0) = ldexp(*fpu_st(c, 0), (int)*fpu_st(c, 1));");
            return true;
        }
        _ => false,
    }
}
