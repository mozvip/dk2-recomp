use serde::{Deserialize, Serialize};
use std::fs;
use std::path::{Path, PathBuf};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
pub enum Renderer {
    Vulkan,
    OpenGL,
}

pub const RESOLUTION_PRESETS: &[(u32, u32, &str)] = &[
    (640, 480, "640×480 (4:3)"),
    (800, 600, "800×600 (4:3)"),
    (1024, 768, "1024×768 (4:3 — Default)"),
    (1280, 720, "1280×720 (16:9 — 720p)"),
    (1280, 800, "1280×800 (16:10)"),
    (1280, 1024, "1280×1024 (5:4)"),
    (1366, 768, "1366×768 (16:9)"),
    (1600, 900, "1600×900 (16:9)"),
    (1600, 1200, "1600×1200 (4:3)"),
    (1920, 1080, "1920×1080 (16:9 — 1080p)"),
    (1920, 1200, "1920×1200 (16:10)"),
    (2560, 1080, "2560×1080 (21:9)"),
    (2560, 1440, "2560×1440 (16:9 — 1440p)"),
    (3440, 1440, "3440×1440 (21:9 — Ultrawide)"),
    (3840, 2160, "3840×2160 (16:9 — 4K)"),
];

#[derive(Debug, Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct LauncherConfig {
    pub repo_dir: String,
    pub game_dir: String,
    pub renderer: Renderer,

    /* Display & Startup */
    pub res_width: u32,
    pub res_height: u32,
    pub fullscreen: bool,
    pub skip_movies: bool,
    pub force_2d_menu: bool,
    pub fps_limit: u32,
    pub show_fps_hud: bool,

    /* Graphics & Enhancements */
    pub enhancements_enabled: bool,
    pub msaa: u32,
    pub aniso: u32,
    pub ssao: bool,
    pub bloom: bool,
    pub ray_tracing: bool,
    pub path_tracing: bool,

    /* Textures */
    pub replace_textures: bool,
    pub dump_textures: bool,
    pub custom_tex_dir: String,

    /* Audio */
    pub no_audio: bool,

    /* Build */
    pub build_type: String,
    pub use_clang: bool,

    /* Updates */
    pub check_updates_on_startup: bool,
}

impl Default for LauncherConfig {
    fn default() -> Self {
        Self {
            repo_dir: detect_repo_root()
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_default(),
            game_dir: detect_game_dir()
                .map(|p| p.to_string_lossy().into_owned())
                .unwrap_or_default(),
            renderer: Renderer::Vulkan,
            res_width: 1024,
            res_height: 768,
            fullscreen: false,
            skip_movies: false,
            force_2d_menu: false,
            fps_limit: 60,
            show_fps_hud: false,
            enhancements_enabled: true,
            msaa: 4,
            aniso: 16,
            ssao: true,
            bloom: true,
            ray_tracing: true,
            path_tracing: false,
            replace_textures: true,
            dump_textures: false,
            custom_tex_dir: String::new(),
            no_audio: false,
            build_type: "RelWithDebInfo".to_string(),
            use_clang: true,
            check_updates_on_startup: true,
        }
    }
}

impl LauncherConfig {
    pub fn config_path() -> PathBuf {
        if let Ok(rl_data) = std::env::var("RECOMPLAUNCHER_DATA") {
            if !rl_data.is_empty() {
                return PathBuf::from(rl_data).join("launcher.json");
            }
        }
        #[cfg(target_os = "windows")]
        if let Ok(appdata) = std::env::var("APPDATA") {
            if !appdata.is_empty() {
                return PathBuf::from(appdata).join("dk2-recomp").join("launcher.json");
            }
        }
        if let Ok(xdg) = std::env::var("XDG_CONFIG_HOME") {
            if !xdg.is_empty() {
                return PathBuf::from(xdg).join("dk2-recomp").join("launcher.json");
            }
        }
        if let Ok(home) = std::env::var("HOME").or_else(|_| std::env::var("USERPROFILE")) {
            return PathBuf::from(home)
                .join(".config")
                .join("dk2-recomp")
                .join("launcher.json");
        }
        PathBuf::from(".dk2-launcher.json")
    }

    pub fn load() -> Self {
        let path = Self::config_path();
        if let Ok(data) = fs::read_to_string(&path) {
            if let Ok(mut cfg) = serde_json::from_str::<LauncherConfig>(&data) {
                if let Some(root) = detect_repo_root() {
                    cfg.repo_dir = root.to_string_lossy().into_owned();
                } else if !is_repo_root(Path::new(&cfg.repo_dir)) {
                    cfg.repo_dir.clear();
                }
                if cfg.game_dir.is_empty() || find_dk2_exe(Path::new(&cfg.game_dir)).is_none() {
                    if let Some(gd) = detect_game_dir() {
                        cfg.game_dir = gd.to_string_lossy().into_owned();
                    }
                }
                cfg.res_width = cfg.res_width.clamp(640, 3840);
                cfg.res_height = cfg.res_height.clamp(480, 2160);
                return cfg;
            }
        }
        Self::default()
    }

    pub fn save(&self) {
        let path = Self::config_path();
        if let Some(parent) = path.parent() {
            let _ = fs::create_dir_all(parent);
        }
        if let Ok(json) = serde_json::to_string_pretty(self) {
            let _ = fs::write(path, json);
        }
    }

    pub fn env_pairs(&self) -> Vec<(String, String)> {
        let mut env = Vec::new();
        env.push((
            "DK2_RENDERER".into(),
            match self.renderer {
                Renderer::Vulkan => "vulkan".into(),
                Renderer::OpenGL => "opengl".into(),
            },
        ));
        let rw = self.res_width.clamp(640, 3840);
        let rh = self.res_height.clamp(480, 2160);
        env.push(("DK2_RES".into(), format!("{rw}x{rh}")));
        env.push(("DK2_FULLSCREEN".into(), b(self.fullscreen)));
        env.push(("DK2_NOMOVIES".into(), b(self.skip_movies)));
        env.push(("DK2_FE2D".into(), b(self.force_2d_menu)));
        env.push(("DK2_FPS_LIMIT".into(), self.fps_limit.to_string()));
        env.push(("DK2_FPS_HUD".into(), b(self.show_fps_hud)));
        env.push(("DK2_ENHANCEMENTS".into(), b(self.enhancements_enabled)));
        env.push(("DK2_MSAA".into(), self.msaa.to_string()));
        env.push(("DK2_ANISO".into(), self.aniso.to_string()));
        env.push(("DK2_SSAO".into(), b(self.ssao)));
        env.push(("DK2_BLOOM".into(), b(self.bloom)));
        env.push(("DK2_RT".into(), b(self.ray_tracing)));
        env.push(("DK2_PT".into(), b(self.path_tracing)));
        env.push(("DK2_REPLACE_TEXTURES".into(), b(self.replace_textures)));
        env.push(("DK2_DUMP_TEXTURES".into(), b(self.dump_textures)));
        env.push(("DK2_NO_AUDIO".into(), b(self.no_audio)));
        if !self.custom_tex_dir.trim().is_empty() {
            env.push(("DK2_TEX_DIR".into(), self.custom_tex_dir.trim().to_string()));
        }
        env
    }
}

fn b(v: bool) -> String {
    if v { "1".into() } else { "0".into() }
}

pub fn is_repo_root(p: &Path) -> bool {
    p.join("CMakeLists.txt").is_file()
        && p.join("runtime").join("shaders").join("dk2.vert").is_file()
}

pub fn detect_repo_root() -> Option<PathBuf> {
    if let Ok(exe) = std::env::current_exe() {
        let canon = fs::canonicalize(&exe).ok();
        for start in std::iter::once(exe).chain(canon) {
            for ancestor in start.ancestors() {
                if is_repo_root(ancestor) {
                    return Some(ancestor.to_path_buf());
                }
            }
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        for ancestor in cwd.ancestors() {
            if is_repo_root(ancestor) {
                return Some(ancestor.to_path_buf());
            }
        }
    }
    None
}

/// Find `DKII.EXE` case-insensitively inside a game directory.
pub fn find_dk2_exe(game_dir: &Path) -> Option<PathBuf> {
    let direct = game_dir.join("DKII.EXE");
    if direct.is_file() {
        return Some(direct);
    }
    if let Ok(rd) = fs::read_dir(game_dir) {
        for entry in rd.flatten() {
            let name = entry.file_name();
            if name.to_string_lossy().eq_ignore_ascii_case("dkii.exe") && entry.path().is_file() {
                return Some(entry.path());
            }
        }
    }
    None
}

pub fn find_data_dir(game_dir: &Path) -> bool {
    if game_dir.join("Data").is_dir() || game_dir.join("data").is_dir() {
        return true;
    }
    if let Ok(rd) = fs::read_dir(game_dir) {
        for entry in rd.flatten() {
            if entry.file_name().to_string_lossy().eq_ignore_ascii_case("data")
                && entry.path().is_dir()
            {
                return true;
            }
        }
    }
    false
}

pub fn detect_game_dir() -> Option<PathBuf> {
    /* 1. Scan all Steam library folders (native + Flatpak) via libraryfolders.vdf */
    if let Some(found) = detect_steam_game_dir() {
        return Some(found);
    }

    /* 2. Common GOG / Heroic / Lutris / Wine / Windows locations */
    let mut candidates: Vec<PathBuf> = Vec::new();
    #[cfg(target_os = "windows")]
    {
        candidates.push(PathBuf::from(r"C:\GOG Games\Dungeon Keeper 2"));
        candidates.push(PathBuf::from(r"C:\Program Files (x86)\GOG Galaxy\Games\Dungeon Keeper 2"));
        candidates.push(PathBuf::from(r"C:\Program Files (x86)\Bullfrog\Dungeon Keeper 2"));
    }
    if let Ok(home) = std::env::var("HOME").or_else(|_| std::env::var("USERPROFILE")) {
        let h = PathBuf::from(home);
        candidates.extend([
            h.join("Games/Heroic/Dungeon Keeper 2"),
            h.join("Games/dungeon-keeper-2"),
            h.join("Games/Dungeon Keeper 2"),
            h.join("GOG Games/Dungeon Keeper 2"),
            h.join(".wine/drive_c/GOG Games/Dungeon Keeper 2"),
            h.join(".wine/drive_c/Program Files (x86)/Bullfrog/Dungeon Keeper 2"),
            h.join(".wine/drive_c/Program Files/Bullfrog/Dungeon Keeper 2"),
        ]);
    }
    for c in candidates {
        if find_dk2_exe(&c).is_some() {
            return Some(c);
        }
    }
    None
}

fn detect_steam_game_dir() -> Option<PathBuf> {
    let mut steam_roots: Vec<PathBuf> = Vec::new();
    #[cfg(target_os = "windows")]
    {
        steam_roots.push(PathBuf::from(r"C:\Program Files (x86)\Steam"));
        steam_roots.push(PathBuf::from(r"C:\Program Files\Steam"));
    }
    if let Ok(home) = std::env::var("HOME").or_else(|_| std::env::var("USERPROFILE")) {
        let h = PathBuf::from(home);
        steam_roots.extend([
            h.join(".local/share/Steam"),
            h.join(".steam/steam"),
            h.join(".steam/root"),
            h.join(".var/app/com.valvesoftware.Steam/.local/share/Steam"),
            h.join("snap/steam/common/.local/share/Steam"),
            h.join("Library/Application Support/Steam"),
        ]);
    }

    let mut libraries: Vec<PathBuf> = Vec::new();
    for root in &steam_roots {
        if !root.is_dir() {
            continue;
        }
        push_unique_dir(&mut libraries, root.clone());
        let vdf_paths = [
            root.join("steamapps/libraryfolders.vdf"),
            root.join("config/libraryfolders.vdf"),
        ];
        for vdf in &vdf_paths {
            if let Ok(text) = fs::read_to_string(vdf) {
                for lib in parse_vdf_paths(&text) {
                    push_unique_dir(&mut libraries, PathBuf::from(lib));
                }
            }
        }
    }

    /* Check each Steam library for appmanifest_2616460.acf (DK2 Steam AppID) or common/ folders */
    for lib in &libraries {
        let steamapps = lib.join("steamapps");
        let common = steamapps.join("common");

        /* Check Steam AppID 2616460 manifest first */
        let manifest = steamapps.join("appmanifest_2616460.acf");
        if let Ok(text) = fs::read_to_string(&manifest) {
            if let Some(install_dir) = parse_vdf_key(&text, "installdir") {
                let cand = common.join(install_dir);
                if find_dk2_exe(&cand).is_some() {
                    return Some(cand);
                }
            }
        }

        /* Check direct common folder names */
        for name in ["Dungeon Keeper 2", "Dungeon Keeper II", "DungeonKeeper2"] {
            let cand = common.join(name);
            if find_dk2_exe(&cand).is_some() {
                return Some(cand);
            }
        }

        /* Fallback: scan steamapps/common for any folder containing DKII.EXE */
        if let Ok(rd) = fs::read_dir(&common) {
            for entry in rd.flatten() {
                let p = entry.path();
                if p.is_dir() {
                    let lname = entry.file_name().to_string_lossy().to_ascii_lowercase();
                    if lname.contains("dungeon") && lname.contains("keeper") && find_dk2_exe(&p).is_some() {
                        return Some(p);
                    }
                }
            }
        }
    }

    None
}

fn push_unique_dir(list: &mut Vec<PathBuf>, p: PathBuf) {
    let canon = fs::canonicalize(&p).unwrap_or(p);
    if canon.is_dir() && !list.contains(&canon) {
        list.push(canon);
    }
}

fn parse_vdf_paths(text: &str) -> Vec<String> {
    let mut out = Vec::new();
    for line in text.lines() {
        if let Some(val) = extract_vdf_kv(line, "path") {
            out.push(val.replace("\\\\", "\\"));
        }
    }
    out
}

fn parse_vdf_key(text: &str, key: &str) -> Option<String> {
    for line in text.lines() {
        if let Some(val) = extract_vdf_kv(line, key) {
            return Some(val);
        }
    }
    None
}

fn extract_vdf_kv(line: &str, wanted_key: &str) -> Option<String> {
    let mut parts = Vec::new();
    let mut chars = line.chars().peekable();
    while let Some(ch) = chars.next() {
        if ch == '"' {
            let mut s = String::new();
            while let Some(c) = chars.next() {
                if c == '"' {
                    break;
                }
                if c == '\\' {
                    if let Some(next_c) = chars.next() {
                        s.push(next_c);
                    }
                } else {
                    s.push(c);
                }
            }
            parts.push(s);
        }
    }
    if parts.len() >= 2 && parts[0].eq_ignore_ascii_case(wanted_key) {
        Some(parts[1].clone())
    } else {
        None
    }
}
