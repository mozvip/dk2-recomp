use crate::config::{find_data_dir, find_dk2_exe, is_repo_root};
use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::SystemTime;

#[derive(Debug, Clone)]
pub struct DepStatus {
    pub name: &'static str,
    pub ok: bool,
    pub detail: String,
}

#[derive(Debug, Clone, Default)]
pub struct ProjectStatus {
    pub repo_ok: bool,
    pub exe_path: Option<String>,
    pub data_ok: bool,
    pub lifted_ok: bool,
    pub binary_ok: bool,
    pub binary_outdated: bool,
    pub has_clang: bool,
    pub has_gcc: bool,
    pub deps: Vec<DepStatus>,
}

pub fn recomp_binary_name() -> &'static str {
    if cfg!(target_os = "windows") {
        "dk2_recomp.exe"
    } else {
        "dk2_recomp"
    }
}

pub fn lifter_binary_name() -> &'static str {
    if cfg!(target_os = "windows") {
        "dk2-lifter.exe"
    } else {
        "dk2-lifter"
    }
}

pub fn find_lifter_binary(repo_dir: &str) -> Option<PathBuf> {
    let name = lifter_binary_name();
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let sibling = dir.join(name);
            if sibling.is_file() {
                return Some(sibling);
            }
        }
    }
    if !repo_dir.is_empty() {
        let built = Path::new(repo_dir)
            .join("tools")
            .join("dk2-lifter")
            .join("target")
            .join("release")
            .join(name);
        if built.is_file() {
            return Some(built);
        }
    }
    None
}

impl ProjectStatus {
    pub fn refresh(repo_dir: &str, game_dir: &str) -> Self {
        let repo = Path::new(repo_dir);
        let game = Path::new(game_dir);

        let repo_ok = is_repo_root(repo);
        let exe_path = if !game_dir.is_empty() {
            find_dk2_exe(game).map(|p| p.to_string_lossy().into_owned())
        } else {
            None
        };
        let data_ok = !game_dir.is_empty() && find_data_dir(game);
        let lifted_ok = repo_ok && repo.join("generated").join("recomp_tables.c").is_file();
        let bin_path = repo.join("build").join(recomp_binary_name());
        let binary_ok = repo_ok && bin_path.is_file();
        let binary_outdated = binary_ok && is_binary_outdated(repo, &bin_path);

        let has_clang = check_cmd("clang", &["--version"]).is_some();
        let has_gcc = check_cmd("gcc", &["--version"]).is_some();

        let mut deps = Vec::new();
        if let Some(lifter) = find_lifter_binary(repo_dir) {
            deps.push(DepStatus {
                name: "dk2-lifter",
                ok: true,
                detail: format!("prebuilt ({})", lifter.display()),
            });
        } else {
            deps.push(tool_dep("cargo", "cargo", &["--version"]));
        }
        deps.push(tool_dep("cmake", "cmake", &["--version"]));
        deps.push(tool_dep("ninja", "ninja", &["--version"]));
        deps.push(DepStatus {
            name: "C/C++ compiler",
            ok: has_clang || has_gcc,
            detail: if has_clang {
                "clang found".into()
            } else if has_gcc {
                "gcc found".into()
            } else {
                "missing (install clang or gcc)".into()
            },
        });
        deps.push(tool_dep("glslc", "glslc", &["--version"]));
        deps.push(pkg_dep("SDL2", "sdl2"));
        if cfg!(target_os = "windows") {
            let vk_ok = check_cmd("pkg-config", &["--modversion", "vulkan"]).is_some()
                || std::env::var("VULKAN_SDK").is_ok();
            deps.push(DepStatus {
                name: "Vulkan",
                ok: vk_ok,
                detail: if vk_ok {
                    "Vulkan headers/loader found".into()
                } else {
                    "install mingw-w64-clang-x86_64-vulkan-devel or Vulkan SDK".into()
                },
            });
            deps.push(DepStatus {
                name: "OpenGL",
                ok: true,
                detail: "built-in (opengl32)".into(),
            });
        } else {
            deps.push(pkg_dep("Vulkan", "vulkan"));
            deps.push(pkg_dep("OpenGL", "gl"));
        }
        deps.push(pkg_dep("FFmpeg (libavcodec)", "libavcodec"));
        deps.push(pkg_dep("libpng", "libpng"));

        Self {
            repo_ok,
            exe_path,
            data_ok,
            lifted_ok,
            binary_ok,
            binary_outdated,
            has_clang,
            has_gcc,
            deps,
        }
    }

    pub fn all_deps_ok(&self) -> bool {
        self.deps.iter().all(|d| d.ok)
    }
}

fn check_cmd(bin: &str, args: &[&str]) -> Option<String> {
    let out = Command::new(bin).args(args).output().ok()?;
    if !out.status.success() {
        return None;
    }
    let text = String::from_utf8_lossy(&out.stdout);
    let line = text.lines().next().unwrap_or("ok").trim().to_string();
    Some(line)
}

fn tool_dep(label: &'static str, bin: &str, args: &[&str]) -> DepStatus {
    match check_cmd(bin, args) {
        Some(ver) => DepStatus {
            name: label,
            ok: true,
            detail: ver,
        },
        None => DepStatus {
            name: label,
            ok: false,
            detail: format!("{bin} not found in PATH"),
        },
    }
}

fn pkg_dep(label: &'static str, pkg: &str) -> DepStatus {
    match check_cmd("pkg-config", &["--modversion", pkg]) {
        Some(ver) => DepStatus {
            name: label,
            ok: true,
            detail: format!("v{ver}"),
        },
        None => DepStatus {
            name: label,
            ok: false,
            detail: format!("pkg-config '{pkg}' missing"),
        },
    }
}

fn is_binary_outdated(repo: &Path, bin_path: &Path) -> bool {
    let Ok(bin_mtime) = fs::metadata(bin_path).and_then(|m| m.modified()) else {
        return false;
    };

    for file in ["CMakeLists.txt", "VERSION"] {
        if let Ok(mtime) = fs::metadata(repo.join(file)).and_then(|m| m.modified()) {
            if mtime > bin_mtime {
                return true;
            }
        }
    }

    dir_has_newer_file(&repo.join("runtime"), bin_mtime)
}

fn dir_has_newer_file(dir: &Path, threshold: SystemTime) -> bool {
    let Ok(entries) = fs::read_dir(dir) else {
        return false;
    };
    for entry in entries.flatten() {
        let path = entry.path();
        if path.is_dir() {
            if dir_has_newer_file(&path, threshold) {
                return true;
            }
        } else if let Ok(mtime) = fs::metadata(&path).and_then(|m| m.modified()) {
            if mtime > threshold {
                return true;
            }
        }
    }
    false
}
