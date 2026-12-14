mod discover;
mod lifter;
mod pe;

use std::collections::HashSet;
use std::env;
use std::fmt::Write as _;
use std::fs;
use std::path::PathBuf;

use discover::discover_functions;
use lifter::{LiftStats, lift_function};
use pe::PeImage;

fn write_if_changed(path: &std::path::Path, content: &str) {
    if let Ok(existing) = fs::read_to_string(path) {
        if existing == content {
            return;
        }
    }
    fs::write(path, content).expect("write generated file");
}

fn main() {
    let args: Vec<String> = env::args().collect();
    let mut input: Option<PathBuf> = None;
    let mut out_dir: Option<PathBuf> = None;
    let mut chunk_size: usize = 250;

    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "--input" | "-i" => {
                i += 1;
                input = args.get(i).map(PathBuf::from);
            }
            "--out" | "-o" => {
                i += 1;
                out_dir = args.get(i).map(PathBuf::from);
            }
            "--chunk-size" => {
                i += 1;
                if let Some(s) = args.get(i).and_then(|v| v.parse().ok()) {
                    chunk_size = s;
                }
            }
            _ => {}
        }
        i += 1;
    }

    let input = input.unwrap_or_else(|| {
        PathBuf::from("/mnt/Games2T/SteamLibrary/steamapps/common/Dungeon Keeper 2/DKII.EXE")
    });
    let out_dir = out_dir.unwrap_or_else(|| PathBuf::from("../../generated"));

    let raw = fs::read(&input).unwrap_or_else(|e| {
        eprintln!("Failed to read {}: {e}", input.display());
        std::process::exit(1);
    });
    let pe = PeImage::parse(raw).unwrap_or_else(|e| {
        eprintln!("PE32 parse error: {e}");
        std::process::exit(1);
    });

    println!(
        "Parsed {} ({} sections, {} imports, image_base=0x{:08x}, entry=0x{:08x})",
        input.display(),
        pe.sections.len(),
        pe.imports.len(),
        pe.image_base,
        pe.entry_va
    );

    let funcs = discover_functions(&pe);
    println!("Discovered {} functions across executable sections", funcs.len());

    fs::create_dir_all(&out_dir).expect("create out_dir");

    let known_funcs: HashSet<u32> = funcs.iter().map(|f| f.start_va).collect();

    // 1. Emit recomp_decls.h
    let mut decls = String::with_capacity(funcs.len() * 32 + 256);
    decls.push_str("#ifndef DK2_RECOMP_DECLS_H\n#define DK2_RECOMP_DECLS_H\n#include \"recomp_cpu.h\"\n\n");
    for f in &funcs {
        let _ = writeln!(decls, "void sub_{:08x}(CpuState *c);", f.start_va);
    }
    decls.push_str("\n#endif\n");
    write_if_changed(&out_dir.join("recomp_decls.h"), &decls);

    // 2. Emit lifted C chunks
    let mut stats = LiftStats::default();
    let num_chunks = funcs.len().div_ceil(chunk_size.max(1));
    for (chunk_idx, slice) in funcs.chunks(chunk_size.max(1)).enumerate() {
        let mut src = String::with_capacity(slice.len() * 512);
        src.push_str("#include \"recomp_decls.h\"\n\n");
        for &f in slice {
            src.push_str(&lift_function(&pe, f, &known_funcs, &mut stats));
        }
        let filename = format!("recomp_chunk_{chunk_idx:03}.c");
        write_if_changed(&out_dir.join(filename), &src);
    }
    // Remove only stale chunk files beyond num_chunks
    if let Ok(entries) = fs::read_dir(&out_dir) {
        for entry in entries.flatten() {
            let p = entry.path();
            if let Some(name) = p.file_name().and_then(|n| n.to_str()) {
                if let Some(rest) = name.strip_prefix("recomp_chunk_").and_then(|r| r.strip_suffix(".c")) {
                    if rest.parse::<usize>().is_ok_and(|idx| idx >= num_chunks) {
                        let _ = fs::remove_file(p);
                    }
                }
            }
        }
    }

    // 3. Emit recomp_tables.c (sorted function dispatch table + IAT metadata)
    let mut tables = String::with_capacity(funcs.len() * 48 + pe.imports.len() * 64 + 512);
    tables.push_str("#include \"recomp_decls.h\"\n#include \"recomp_dispatch.h\"\n\n");
    let _ = writeln!(tables, "const uint32_t g_recomp_entry_va   = 0x{:08x}u;", pe.entry_va);
    let _ = writeln!(tables, "const uint32_t g_recomp_image_base = 0x{:08x}u;\n", pe.image_base);

    tables.push_str("const RecompFnEntry g_recomp_fn_table[] = {\n");
    for f in &funcs {
        let _ = writeln!(tables, "    {{ 0x{:08x}u, sub_{:08x} }},", f.start_va, f.start_va);
    }
    tables.push_str("};\n");
    let _ = writeln!(tables, "const uint32_t g_recomp_fn_count = {};\n", funcs.len());

    tables.push_str("const RecompIatEntry g_recomp_iat_table[] = {\n");
    for imp in &pe.imports {
        let dll = imp.dll.replace('\\', "\\\\").replace('"', "\\\"");
        let name = imp.name.replace('\\', "\\\\").replace('"', "\\\"");
        let ord = imp.ordinal.unwrap_or(0);
        let _ = writeln!(
            tables,
            "    {{ 0x{:08x}u, \"{dll}\", \"{name}\", {ord}u }},",
            imp.iat_va
        );
    }
    tables.push_str("};\n");
    let _ = writeln!(tables, "const uint32_t g_recomp_iat_count = {};\n", pe.imports.len());
    write_if_changed(&out_dir.join("recomp_tables.c"), &tables);

    let pct = if stats.total_instrs > 0 {
        (stats.lifted_instrs as f64 / stats.total_instrs as f64) * 100.0
    } else {
        0.0
    };
    println!(
        "Lifted {} functions into {} chunks ({} / {} instructions lifted = {:.2}%, {} stubs)",
        stats.functions,
        funcs.len().div_ceil(chunk_size.max(1)),
        stats.lifted_instrs,
        stats.total_instrs,
        pct,
        stats.unimplemented_instrs
    );
}
