use crate::checks::{find_lifter_binary, recomp_binary_name};
use crate::config::{detect_repo_root, find_data_dir, find_dk2_exe};
use crate::updater::{
    self, compare_versions, fetch_latest_release, format_bytes, install_update, installed_version,
    UpdateComparison, UpdateProgress,
};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::atomic::AtomicBool;

/// Returns `Some(exit_code)` if a headless CLI subcommand (`--prepare`, `--play`, `--check-update`,
/// `--update`, or `--version`) was handled, or `None` to proceed with launching the GUI.
pub fn maybe_run_cli() -> Option<i32> {
    let args: Vec<String> = std::env::args().skip(1).collect();
    if args.is_empty() {
        return None;
    }

    if args.iter().any(|a| a == "--version" || a == "-V") {
        println!("dk2-launcher {}", updater::CURRENT_VERSION);
        return Some(0);
    }

    if args.iter().any(|a| a == "--check-update") {
        return Some(run_check_update());
    }

    if args.iter().any(|a| a == "--update") {
        let force = args.iter().any(|a| a == "--force");
        return Some(run_update(force));
    }

    if let Some(game_dir) = extract_flag_value(&args, "--prepare") {
        let force = args.iter().any(|a| a == "--force");
        return Some(run_prepare(&game_dir, force));
    }

    if let Some(game_dir) = extract_flag_value(&args, "--play") {
        return Some(run_play(&game_dir, &args));
    }

    None
}

fn run_check_update() -> i32 {
    let repo_dir = detect_repo_root().unwrap_or_default();
    let current = installed_version(&repo_dir);
    match fetch_latest_release() {
        Ok(rel) => {
            match compare_versions(&current, &rel.tag_name) {
                UpdateComparison::UpdateAvailable => {
                    println!(
                        "Update available: {} -> {} ({})",
                        current, rel.tag_name, rel.html_url
                    );
                }
                UpdateComparison::UpToDate => {
                    println!("Up to date ({current}).");
                }
                UpdateComparison::Ahead => {
                    println!(
                        "Current build ({current}) is ahead of latest release ({}).",
                        rel.tag_name
                    );
                }
                UpdateComparison::Unknown => {
                    println!(
                        "Current version: {current}; latest GitHub release: {} ({})",
                        rel.tag_name, rel.html_url
                    );
                }
            }
            0
        }
        Err(e) => {
            eprintln!("Failed to check for updates: {e}");
            1
        }
    }
}

fn run_update(force: bool) -> i32 {
    let Some(repo_dir) = detect_repo_root() else {
        eprintln!(
            "Could not locate dk2-recomp install directory (missing CMakeLists.txt / runtime/)."
        );
        return 1;
    };
    let current = installed_version(&repo_dir);
    let release = match fetch_latest_release() {
        Ok(r) => r,
        Err(e) => {
            eprintln!("Failed to fetch latest release: {e}");
            return 1;
        }
    };

    let cmp = compare_versions(&current, &release.tag_name);
    if !force && matches!(cmp, UpdateComparison::UpToDate | UpdateComparison::Ahead) {
        println!(
            "Already up to date (current: {current}, latest: {}). Pass --force to reinstall.",
            release.tag_name
        );
        return 0;
    }

    println!("Updating dk2-recomp: {current} -> {}...", release.tag_name);
    let cancel = AtomicBool::new(false);
    let mut last_pct: u64 = 101;
    let mut on_progress = |p: UpdateProgress| match p {
        UpdateProgress::Downloading { downloaded, total } => {
            if total > 0 {
                let pct = (downloaded * 100) / total;
                if pct != last_pct && (pct % 10 == 0 || pct == 100) {
                    last_pct = pct;
                    println!(
                        "Downloading: {} / {} ({pct}%)",
                        format_bytes(downloaded),
                        format_bytes(total)
                    );
                }
            }
        }
        UpdateProgress::Stage(s) => println!("{s}"),
        UpdateProgress::Log(_) => {}
    };

    match install_update(&repo_dir, &release, &cancel, &mut on_progress) {
        Ok(outcome) => {
            println!(
                "Successfully updated to {}! Run 'dk2-launcher --prepare=<game_dir>' or open the launcher to rebuild dk2_recomp.",
                outcome.new_version
            );
            0
        }
        Err(e) => {
            eprintln!("Update failed: {e}");
            1
        }
    }
}

fn extract_flag_value(args: &[String], flag: &str) -> Option<String> {
    let prefix = format!("{flag}=");
    for (i, a) in args.iter().enumerate() {
        if let Some(val) = a.strip_prefix(&prefix) {
            return Some(val.to_string());
        }
        if a == flag {
            if let Some(val) = args.get(i + 1) {
                return Some(val.clone());
            }
        }
    }
    None
}

fn out_root(install_root: &Path) -> PathBuf {
    if let Ok(rl_data) = std::env::var("RECOMPLAUNCHER_DATA") {
        if !rl_data.is_empty() {
            return PathBuf::from(rl_data);
        }
    }
    install_root.to_path_buf()
}

fn has_tool(bin: &str) -> bool {
    Command::new(bin)
        .arg("--version")
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .status()
        .map(|s| s.success())
        .unwrap_or(false)
}

fn run_step(program: &str, args: &[String], cwd: &Path) -> Result<(), String> {
    let output = Command::new(program)
        .args(args)
        .current_dir(cwd)
        .output()
        .map_err(|e| format!("Failed to start '{program}': {e}"))?;
    if output.status.success() {
        return Ok(());
    }
    let stderr = String::from_utf8_lossy(&output.stderr);
    let stdout = String::from_utf8_lossy(&output.stdout);
    let tail: Vec<&str> = stderr
        .lines()
        .chain(stdout.lines())
        .filter(|l| !l.trim().is_empty())
        .rev()
        .take(8)
        .collect();
    let msg = tail.into_iter().rev().collect::<Vec<_>>().join("\n");
    Err(format!(
        "'{program}' exited with {}: {msg}",
        output.status
    ))
}

fn run_prepare(game_dir: &str, force: bool) -> i32 {
    let Some(install_root) = detect_repo_root() else {
        eprintln!("Could not locate dk2-recomp install directory (missing CMakeLists.txt / runtime/).");
        return 1;
    };

    let game_path = Path::new(game_dir);
    let Some(dk2_exe) = find_dk2_exe(game_path) else {
        println!("wrong-input game Missing DKII.EXE in the selected Dungeon Keeper 2 folder.");
        return 1;
    };
    if !find_data_dir(game_path) {
        println!("wrong-input game Missing Data/ folder in the selected Dungeon Keeper 2 folder.");
        return 1;
    }

    let root = out_root(&install_root);
    let gen_dir = root.join("generated");
    let build_dir = root.join("build");
    let bin_path = build_dir.join(recomp_binary_name());

    if !force && bin_path.is_file() && gen_dir.join("recomp_tables.c").is_file() {
        let bin_mtime = std::fs::metadata(&bin_path).and_then(|m| m.modified()).ok();
        let cmake_mtime = std::fs::metadata(install_root.join("CMakeLists.txt"))
            .and_then(|m| m.modified())
            .ok();
        if let (Some(bm), Some(cm)) = (bin_mtime, cmake_mtime) {
            if bm >= cm {
                println!("progress 1 Already built");
                return 0;
            }
        }
    }

    let _ = std::fs::create_dir_all(&gen_dir);
    let _ = std::fs::create_dir_all(&build_dir);

    println!("progress 0.1 Lifting DKII.EXE to C11...");
    let lifter_res = if let Some(lifter) = find_lifter_binary(&install_root.to_string_lossy()) {
        run_step(
            &lifter.to_string_lossy(),
            &[
                "--input".into(),
                dk2_exe.to_string_lossy().into_owned(),
                "--out".into(),
                gen_dir.to_string_lossy().into_owned(),
            ],
            &install_root,
        )
    } else {
        run_step(
            "cargo",
            &[
                "run".into(),
                "--release".into(),
                "--".into(),
                "--input".into(),
                dk2_exe.to_string_lossy().into_owned(),
                "--out".into(),
                gen_dir.to_string_lossy().into_owned(),
            ],
            &install_root.join("tools").join("dk2-lifter"),
        )
    };
    if let Err(e) = lifter_res {
        eprintln!("{e}");
        return 1;
    }

    println!("progress 0.4 Configuring CMake & Ninja...");
    let (cc, cxx) = if has_tool("clang") {
        ("clang", "clang++")
    } else if has_tool("gcc") {
        ("gcc", "g++")
    } else {
        eprintln!(
            "No C/C++ compiler found. On Windows, install MSYS2 (C:\\msys64) with CLANG64 packages."
        );
        return 1;
    };

    let cmake_args = vec![
        "-S".into(),
        install_root.to_string_lossy().into_owned(),
        "-B".into(),
        build_dir.to_string_lossy().into_owned(),
        "-G".into(),
        "Ninja".into(),
        format!("-DCMAKE_C_COMPILER={cc}"),
        format!("-DCMAKE_CXX_COMPILER={cxx}"),
        "-DCMAKE_BUILD_TYPE=RelWithDebInfo".into(),
        format!("-DDK2_GENERATED_DIR={}", gen_dir.to_string_lossy()),
    ];
    if let Err(e) = run_step("cmake", &cmake_args, &install_root) {
        eprintln!("{e}");
        return 1;
    }

    println!("progress 0.6 Compiling dk2_recomp native binary & Vulkan shaders...");
    let jobs = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(4);
    let build_args = vec![
        "--build".into(),
        build_dir.to_string_lossy().into_owned(),
        format!("-j{jobs}"),
    ];
    if let Err(e) = run_step("cmake", &build_args, &install_root) {
        eprintln!("{e}");
        return 1;
    }

    if !bin_path.is_file() {
        eprintln!("Build succeeded but binary was not found at {}", bin_path.display());
        return 1;
    }

    println!("progress 1 Ready to play!");
    0
}

fn run_play(game_dir: &str, args: &[String]) -> i32 {
    let Some(install_root) = detect_repo_root() else {
        eprintln!("Could not locate dk2-recomp install directory.");
        return 1;
    };

    let bin_name = recomp_binary_name();
    let candidate_data = out_root(&install_root).join("build").join(bin_name);
    let candidate_install = install_root.join("build").join(bin_name);
    let bin_path = if candidate_data.is_file() {
        candidate_data
    } else if candidate_install.is_file() {
        candidate_install
    } else {
        eprintln!("dk2_recomp binary not built yet. Run setup/prepare first.");
        return 1;
    };

    let mut cmd = Command::new(&bin_path);
    cmd.current_dir(&install_root);
    cmd.arg("--game-dir").arg(game_dir);

    let mut renderer = "vulkan";
    let mut i = 0;
    while i < args.len() {
        let a = &args[i];
        if a == "--log-level" && i + 1 < args.len() {
            cmd.arg("--log-level").arg(&args[i + 1]);
            i += 2;
            continue;
        }
        if let Some(lvl) = a.strip_prefix("--log-level=") {
            cmd.arg(format!("--log-level={lvl}"));
            i += 1;
            continue;
        }
        match a.as_str() {
            "--vulkan" => renderer = "vulkan",
            "--opengl" => renderer = "opengl",
            "--fullscreen" => {
                cmd.env("DK2_FULLSCREEN", "1");
            }
            "--windowed" => {
                cmd.env("DK2_FULLSCREEN", "0");
            }
            "--enhancements" => {
                cmd.env("DK2_ENHANCEMENTS", "1");
            }
            "--no-enhancements" => {
                cmd.env("DK2_ENHANCEMENTS", "0");
            }
            "--rt" => {
                cmd.env("DK2_RT", "1");
            }
            "--no-rt" => {
                cmd.env("DK2_RT", "0");
            }
            "--pt" => {
                cmd.env("DK2_PT", "1");
            }
            "--no-pt" => {
                cmd.env("DK2_PT", "0");
            }
            "--ssao" => {
                cmd.env("DK2_SSAO", "1");
            }
            "--no-ssao" => {
                cmd.env("DK2_SSAO", "0");
            }
            "--bloom" => {
                cmd.env("DK2_BLOOM", "1");
            }
            "--no-bloom" => {
                cmd.env("DK2_BLOOM", "0");
            }
            "--nomovies" => {
                cmd.env("DK2_NOMOVIES", "1");
            }
            "--fe2d" => {
                cmd.env("DK2_FE2D", "1");
            }
            "--fps-hud" => {
                cmd.env("DK2_FPS_HUD", "1");
            }
            _ => {}
        }
        i += 1;
    }

    if renderer == "opengl" {
        cmd.arg("--opengl");
        cmd.env("DK2_RENDERER", "opengl");
    } else {
        cmd.arg("--vulkan");
        cmd.env("DK2_RENDERER", "vulkan");
    }

    match cmd.status() {
        Ok(s) => s.code().unwrap_or(0),
        Err(e) => {
            eprintln!("Failed to launch {}: {e}", bin_path.display());
            1
        }
    }
}
