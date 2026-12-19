use std::collections::{BTreeSet, HashSet};

use iced_x86::{Decoder, DecoderOptions, FlowControl, Mnemonic, OpKind};

use crate::pe::PeImage;

#[derive(Debug, Clone, Copy)]
pub struct DiscoveredFunction {
    pub start_va: u32,
    pub end_va: u32,
}

/// Discovers function start addresses across all executable PE sections using:
/// 1. PE entry point
/// 2. Direct `call rel32` targets found by linear decode of executable sections
/// 3. 4-byte aligned code pointers in `.rdata` / `.data` pointing to standard MSVC prologues
pub fn discover_functions(pe: &PeImage) -> Vec<DiscoveredFunction> {
    let mut starts: BTreeSet<u32> = BTreeSet::new();
    let mut heuristic_starts: BTreeSet<u32> = BTreeSet::new();
    let mut cond_branches: Vec<(u32, u32)> = Vec::new();
    // Addresses immediately following a real, non-padding fallthrough instruction (e.g. `8b cc` = `mov ecx, esp`).
    // A 0xCC/0x90/0xC3 byte at `va - 1` inside such an instruction is an operand byte, NOT inter-function padding.
    let mut fallthrough_ends: HashSet<u32> = HashSet::new();
    // Addresses immediately following an unconditional/indirect branch (e.g. `e9 xx xx xx xx` ending right on
    // a 16-byte boundary with zero padding bytes before the next function, like 0x00537c30).
    let mut branch_ends: HashSet<u32> = HashSet::new();
    let mut imm_candidates: Vec<u32> = Vec::new();
    starts.insert(pe.entry_va);

    // 1. Scan executable sections for direct CALL targets
    for sec in &pe.sections {
        if !sec.is_executable() {
            continue;
        }
        let len = sec.vsize.min(sec.raw_size) as usize;
        let Some(bytes) = pe.slice_va(sec.va, len) else {
            continue;
        };
        let mut decoder = Decoder::with_ip(32, bytes, sec.va as u64, DecoderOptions::NONE);
        while decoder.can_decode() {
            let instr = decoder.decode();
            if instr.is_invalid() {
                continue;
            }
            if instr.flow_control() == FlowControl::Next
                && !matches!(instr.mnemonic(), Mnemonic::Nop | Mnemonic::Int3)
                && !is_alignment_nop(&instr)
            {
                fallthrough_ends.insert(instr.next_ip() as u32);
            } else if matches!(
                instr.flow_control(),
                FlowControl::UnconditionalBranch | FlowControl::IndirectBranch
            ) {
                branch_ends.insert(instr.next_ip() as u32);
            }
            if instr.flow_control() == FlowControl::Call
                && matches!(instr.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16)
            {
                let target = instr.near_branch32();
                if pe.va_is_executable(target) {
                    starts.insert(target);
                }
            }
            // Record intra-function conditional branches so heuristic starts can never split a function
            if instr.flow_control() == FlowControl::ConditionalBranch
                && matches!(instr.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16)
            {
                let src = instr.ip() as u32;
                let target = instr.near_branch32();
                if pe.va_is_executable(target) {
                    cond_branches.push((src, target));
                }
            }
            // Catch inter-function tail jumps (e.g. `jmp 0x005baec0` from CRT$XCU / thunk wrappers)
            if instr.flow_control() == FlowControl::UnconditionalBranch
                && matches!(instr.op0_kind(), OpKind::NearBranch32 | OpKind::NearBranch16)
            {
                let target = instr.near_branch32();
                if (target & 0xF) == 0 && pe.va_is_executable(target) && looks_like_prologue(pe, target, &fallthrough_ends) {
                    heuristic_starts.insert(target);
                }
            }
            // Catch callbacks / function pointers passed as Immediate32 (e.g. `push 0x005573c0`, `push 0x005b6740`)
            for op in 0..instr.op_count() {
                if instr.op_kind(op) == OpKind::Immediate32 {
                    let imm = instr.immediate32();
                    if (imm & 0xF) == 0 && pe.va_is_executable(imm) {
                        imm_candidates.push(imm);
                    }
                }
            }
        }

        // Also catch 16-byte-aligned MSVC `push ebp; mov ebp, esp` functions preceded by NOP/INT3 padding
        for off in (16..bytes.len().saturating_sub(3)).step_by(16) {
            let va = sec.va + off as u32;
            if matches!(bytes[off - 1], 0x90 | 0xCC)
                && !fallthrough_ends.contains(&va)
                && bytes[off] == 0x55
                && bytes[off + 1] == 0x8B
                && bytes[off + 2] == 0xEC
            {
                starts.insert(va);
            }
        }
    }

    // 1b. Resolve Immediate32 callback candidates now that fallthrough_ends and branch_ends are complete
    for imm in imm_candidates {
        if looks_like_prologue(pe, imm, &fallthrough_ends) {
            starts.insert(imm);
        } else if branch_ends.contains(&imm) && looks_like_prologue_body(pe, imm) {
            heuristic_starts.insert(imm);
        }
    }

    // 2. Scan read-only / initialized data sections for vtable & callback function pointers
    for sec in &pe.sections {
        if sec.is_executable() || sec.name == ".rsrc" {
            continue;
        }
        let len = sec.raw_size as usize;
        let Some(bytes) = pe.slice_va(sec.va, len) else {
            continue;
        };
        // Scan both 4-byte aligned pointers (vtables, CRT$XCU) and 1-byte-packed (#pragma pack(1))
        // struct tables in .data/.rdata (Bullfrog AI/entity state tables).
        for (off, w) in bytes.windows(4).enumerate() {
            let ptr = u32::from_le_bytes([w[0], w[1], w[2], w[3]]);
            if (off & 3) == 0 {
                if pe.va_is_executable(ptr) {
                    if looks_like_prologue(pe, ptr, &fallthrough_ends) {
                        starts.insert(ptr);
                    } else if (ptr & 0xF) == 0
                        && branch_ends.contains(&ptr)
                        && looks_like_prologue_body(pe, ptr)
                    {
                        // Function preceded directly by `jmp` ending on a 16-byte boundary (zero pad bytes).
                        // Put in heuristic_starts so intra-function conditional branches prune false splits.
                        heuristic_starts.insert(ptr);
                    }
                }
            } else if (ptr & 0xF) == 0 && pe.va_is_executable(ptr) && looks_like_packed_fn(pe, ptr, &fallthrough_ends) {
                starts.insert(ptr);
            }
        }
    }

    // 2b. Merge heuristic starts, pruning any that are targeted or spanned by an intra-function Jcc
    for (src, tgt) in &cond_branches {
        heuristic_starts.remove(tgt);
        let lo = (*src).min(*tgt);
        let hi = (*src).max(*tgt);
        if hi - lo < 0x4000 {
            let to_remove: Vec<u32> = heuristic_starts
                .range((lo + 1)..=hi)
                .copied()
                .collect();
            for s in to_remove {
                heuristic_starts.remove(&s);
            }
        }
    }
    starts.extend(heuristic_starts);

    // 3. Pair sorted start addresses with section-bounded end addresses
    let sorted: Vec<u32> = starts.into_iter().collect();
    let mut out = Vec::with_capacity(sorted.len());
    for (i, &start_va) in sorted.iter().enumerate() {
        let Some(sec) = pe
            .sections
            .iter()
            .find(|s| s.is_executable() && s.contains_va(start_va))
        else {
            continue;
        };
        let sec_end = sec.va.saturating_add(sec.vsize.min(sec.raw_size));
        let next_va = sorted
            .get(i + 1)
            .copied()
            .filter(|&n| n < sec_end)
            .unwrap_or(sec_end);
        if next_va > start_va {
            out.push(DiscoveredFunction {
                start_va,
                end_va: next_va,
            });
        }
    }
    out
}

/// Returns true for multi-byte compiler alignment NOPs like `mov reg, reg` or `lea reg, [reg+0]`.
fn is_alignment_nop(instr: &iced_x86::Instruction) -> bool {
    match instr.mnemonic() {
        Mnemonic::Mov => {
            instr.op0_kind() == OpKind::Register
                && instr.op1_kind() == OpKind::Register
                && instr.op0_register() == instr.op1_register()
        }
        Mnemonic::Lea => {
            instr.op0_kind() == OpKind::Register
                && instr.op1_kind() == OpKind::Memory
                && instr.memory_base() == instr.op0_register()
                && instr.memory_index() == iced_x86::Register::None
                && instr.memory_displacement32() == 0
        }
        _ => false,
    }
}

/// Stricter prologue check for unaligned 1-byte-packed (#pragma pack(1)) tables in .data
/// so random bytes matching a single 0x90 ModRM byte (e.g. `8a 90`) never split an instruction.
fn looks_like_packed_fn(pe: &PeImage, va: u32, fallthrough_ends: &HashSet<u32>) -> bool {
    let Some(b) = pe.slice_va(va, 16) else { return false; };
    if b.len() < 3 { return false; }
    let prev_ok = pe.slice_va(va.wrapping_sub(2), 2).is_some_and(|p| {
        (p[0] == 0x90 && p[1] == 0x90)
            || (p[0] == 0xCC && p[1] == 0xCC)
            || (p[0] == 0xC3 && p[1] == 0x90)
            || (p[1] == 0xC3 && !fallthrough_ends.contains(&va))
    }) || pe.slice_va(va.wrapping_sub(3), 3).is_some_and(|p| p[0] == 0xC2 && p[2] == 0x00);
    if !prev_ok {
        return false;
    }
    matches!(b[0], 0x55 | 0x53 | 0x56 | 0x57 | 0x51 | 0x64 | 0x83 | 0x81 | 0x8B | 0xA0 | 0xA1 | 0xB8 | 0xB9 | 0x6A | 0x68 | 0x33 | 0xC3 | 0xE9)
}

fn looks_like_prologue(pe: &PeImage, va: u32, fallthrough_ends: &HashSet<u32>) -> bool {
    let Some(b) = pe.slice_va(va, 16) else {
        return false;
    };
    if b.len() < 3 {
        return false;
    }
    // Require the preceding byte to look like inter-function padding/ret (0x90/0xCC/0xC3)
    // or `ret imm16` (C2 xx 00) or section start, so random data values or intra-function jumps
    // can never split a function. Reject single-byte 0x90/0xCC/0xC3 matches when linear decode
    // shows that byte was an operand/ModRM byte of a real fallthrough instruction (e.g. `8b cc`
    // = `mov ecx, esp` right before 0x00550020).
    let prev_single_pad = pe
        .slice_va(va.wrapping_sub(1), 1)
        .map_or(true, |p| matches!(p[0], 0x90 | 0xCC | 0xC3) && !fallthrough_ends.contains(&va));
    let prev_ok = prev_single_pad
        || pe
            .slice_va(va.wrapping_sub(3), 3)
            .is_some_and(|p| (p[0] == 0xC2 && p[2] == 0x00) || (p[0] == 0xFF && (p[1] & 0xF8) == 0x60))
        || pe
            .slice_va(va.wrapping_sub(4), 4)
            .is_some_and(|p| pe.va_is_executable(u32::from_le_bytes([p[0], p[1], p[2], p[3]])));
    if !prev_ok {
        return false;
    }
    looks_like_prologue_body(pe, va)
}

fn looks_like_prologue_body(pe: &PeImage, va: u32) -> bool {
    let Some(b) = pe.slice_va(va, 16) else {
        return false;
    };
    if b.len() < 3 {
        return false;
    }
    // 16-byte aligned code pointers in .rdata/.data (MSVC aligns all functions & CRT$XCU thunks to 16 bytes)
    if (va & 0xF) == 0 && !matches!(b[0], 0x00 | 0xCC | 0x90 | 0xFF) {
        let mut dec = Decoder::with_ip(32, b, va as u64, DecoderOptions::NONE);
        let ins = dec.decode();
        if !ins.is_invalid() {
            return true;
        }
    }
    // push ebp; mov ebp, esp  (55 8B EC)
    if b[0] == 0x55 && b[1] == 0x8B && b[2] == 0xEC {
        return true;
    }
    // sub esp, imm8 / imm32 (83 EC .. or 81 EC ..)
    if (b[0] == 0x83 || b[0] == 0x81) && b[1] == 0xEC {
        return true;
    }
    // push ecx/ebx/esi/edi (51/53/56/57) followed by common prologue
    if matches!(b[0], 0x51 | 0x53 | 0x56 | 0x57)
        && matches!(b[1], 0x53 | 0x55 | 0x56 | 0x57 | 0x8B | 0x83 | 0x81)
    {
        return true;
    }
    // MSVC thiscall/constructor thunks: mov ecx, imm32 (B9 ..) or mov eax, imm32 (B8 ..) or push imm (68 .. / 6A ..)
    if matches!(b[0], 0xB8 | 0xB9 | 0x68 | 0x6A | 0x33 | 0x31) {
        let mut dec = Decoder::with_ip(32, b, va as u64, DecoderOptions::NONE);
        let ins = dec.decode();
        if !ins.is_invalid() {
            return true;
        }
    }
    // jmp rel32 thunk (E9 ..) or jmp [iat] (FF 25 ..) or ret (C3 / C2)
    if b[0] == 0xE9 || b[0] == 0xC3 || b[0] == 0xC2 || (b[0] == 0xFF && b[1] == 0x25) {
        return true;
    }
    false
}
