use crate::checks::lifter_binary_name;
use flate2::read::GzDecoder;
use serde::Deserialize;
use std::fs::{self, File};
use std::io::{self, BufWriter, Read, Write};
use std::path::{Component, Path, PathBuf};
use std::process::Command;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

pub const GITHUB_REPO: &str = "mozvip/dk2-recomp";
pub const LATEST_RELEASE_API: &str =
    "https://api.github.com/repos/mozvip/dk2-recomp/releases/latest";
pub const RELEASES_PAGE_URL: &str = "https://github.com/mozvip/dk2-recomp/releases/latest";
pub const CURRENT_VERSION: &str = env!("DK2_LAUNCHER_VERSION");

pub fn launcher_binary_name() -> &'static str {
    if cfg!(target_os = "windows") {
        "dk2-launcher.exe"
    } else {
        "dk2-launcher"
    }
}

pub fn expected_asset_name() -> Option<&'static str> {
    if cfg!(all(target_os = "linux", target_arch = "x86_64")) {
        Some("dk2-recomp-Linux-x64.tar.gz")
    } else if cfg!(all(target_os = "windows", target_arch = "x86_64")) {
        Some("dk2-recomp-Windows-x64.zip")
    } else if cfg!(all(target_os = "macos", target_arch = "aarch64")) {
        Some("dk2-recomp-macOS-arm64.tar.gz")
    } else {
        None
    }
}

pub fn is_git_checkout(repo_dir: &Path) -> bool {
    repo_dir.join(".git").exists()
}

/// Returns the version string to display and compare against GitHub releases.
/// Uses the version embedded in the launcher binary, falling back to `VERSION`
/// if it exists in a non-git release directory and is newer than a placeholder version.
pub fn installed_version(repo_dir: &Path) -> String {
    if !repo_dir.as_os_str().is_empty() && !is_git_checkout(repo_dir) {
        if let Ok(text) = fs::read_to_string(repo_dir.join("VERSION")) {
            let file_ver = text.trim();
            if !file_ver.is_empty()
                && compare_versions(CURRENT_VERSION, file_ver) == UpdateComparison::UpdateAvailable
            {
                return file_ver.to_string();
            }
        }
    }
    CURRENT_VERSION.to_string()
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ParsedVersion {
    pub major: u64,
    pub minor: u64,
    pub patch: u64,
    pub commits_ahead: u64,
    pub prerelease: Option<String>,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum UpdateComparison {
    UpdateAvailable,
    UpToDate,
    Ahead,
    Unknown,
}

pub fn parse_version(raw: &str) -> Option<ParsedVersion> {
    let trimmed = raw.trim();
    let s = trimmed
        .strip_prefix('v')
        .or_else(|| trimmed.strip_prefix('V'))
        .unwrap_or(trimmed);
    if s.is_empty() {
        return None;
    }

    let (core, suffix) = match s.split_once('-') {
        Some((c, rest)) => (c, Some(rest)),
        None => (s, None),
    };

    let mut nums = core.split('.');
    let major: u64 = nums.next()?.parse().ok()?;
    let minor: u64 = nums.next()?.parse().ok()?;
    let patch: u64 = match nums.next() {
        Some(p) => p.parse().ok()?,
        None => 0,
    };
    if nums.next().is_some() {
        return None;
    }

    let mut commits_ahead = 0u64;
    let mut prerelease = None;

    if let Some(suf) = suffix {
        let suf_clean = suf.strip_suffix("-dirty").unwrap_or(suf);
        if suf_clean == "dirty" || suf_clean.is_empty() {
            // Dirty working tree on an exact tag.
        } else if let Some((count_str, hash_part)) = suf_clean.split_once("-g") {
            if let Ok(count) = count_str.parse::<u64>() {
                if !hash_part.is_empty() && hash_part.chars().all(|c| c.is_ascii_hexdigit()) {
                    commits_ahead = count;
                } else {
                    prerelease = Some(suf_clean.to_string());
                }
            } else {
                prerelease = Some(suf_clean.to_string());
            }
        } else {
            prerelease = Some(suf_clean.to_string());
        }
    }

    Some(ParsedVersion {
        major,
        minor,
        patch,
        commits_ahead,
        prerelease,
    })
}

pub fn compare_versions(current: &str, latest: &str) -> UpdateComparison {
    let (Some(cur), Some(lat)) = (parse_version(current), parse_version(latest)) else {
        return UpdateComparison::Unknown;
    };

    let cur_tuple = (cur.major, cur.minor, cur.patch);
    let lat_tuple = (lat.major, lat.minor, lat.patch);

    if lat_tuple > cur_tuple {
        return UpdateComparison::UpdateAvailable;
    }
    if cur_tuple > lat_tuple {
        return UpdateComparison::Ahead;
    }

    // Same major.minor.patch:
    if cur.commits_ahead > 0 && lat.commits_ahead == 0 && lat.prerelease.is_none() {
        return UpdateComparison::Ahead;
    }
    match (&cur.prerelease, &lat.prerelease) {
        (Some(_), None) => UpdateComparison::UpdateAvailable,
        (None, Some(_)) => UpdateComparison::Ahead,
        (Some(c), Some(l)) => {
            if l > c {
                UpdateComparison::UpdateAvailable
            } else if c > l {
                UpdateComparison::Ahead
            } else {
                UpdateComparison::UpToDate
            }
        }
        (None, None) => UpdateComparison::UpToDate,
    }
}

#[derive(Debug, Clone)]
pub struct ReleaseAsset {
    pub name: String,
    pub download_url: String,
    pub size: u64,
}

#[derive(Debug, Clone)]
pub struct ReleaseInfo {
    pub tag_name: String,
    pub name: String,
    pub html_url: String,
    pub body: String,
    pub published_at: String,
    pub asset: Option<ReleaseAsset>,
}

#[derive(Debug, Deserialize)]
struct GhRelease {
    tag_name: String,
    #[serde(default)]
    name: Option<String>,
    #[serde(default)]
    html_url: String,
    #[serde(default)]
    body: Option<String>,
    #[serde(default)]
    published_at: Option<String>,
    #[serde(default)]
    assets: Vec<GhAsset>,
}

#[derive(Debug, Deserialize)]
struct GhAsset {
    name: String,
    browser_download_url: String,
    #[serde(default)]
    size: u64,
}

fn select_platform_asset(assets: &[GhAsset]) -> Option<ReleaseAsset> {
    if let Some(expected) = expected_asset_name() {
        if let Some(found) = assets
            .iter()
            .find(|a| a.name.eq_ignore_ascii_case(expected))
        {
            return Some(ReleaseAsset {
                name: found.name.clone(),
                download_url: found.browser_download_url.clone(),
                size: found.size,
            });
        }
    }

    // Fallback matching by OS + archive extension.
    let (os_key, ext) = if cfg!(target_os = "windows") {
        ("windows", ".zip")
    } else if cfg!(target_os = "macos") {
        ("macos", ".tar.gz")
    } else if cfg!(target_os = "linux") {
        ("linux", ".tar.gz")
    } else {
        return None;
    };

    assets
        .iter()
        .find(|a| {
            let lower = a.name.to_ascii_lowercase();
            lower.contains(os_key) && lower.ends_with(ext)
        })
        .map(|a| ReleaseAsset {
            name: a.name.clone(),
            download_url: a.browser_download_url.clone(),
            size: a.size,
        })
}

fn build_http_agent(read_timeout_secs: u64) -> ureq::Agent {
    ureq::AgentBuilder::new()
        .timeout_connect(Duration::from_secs(15))
        .timeout_read(Duration::from_secs(read_timeout_secs))
        .user_agent(&format!("dk2-launcher/{CURRENT_VERSION}"))
        .build()
}

pub fn fetch_latest_release() -> Result<ReleaseInfo, String> {
    let agent = build_http_agent(30);
    let resp = agent
        .get(LATEST_RELEASE_API)
        .set("Accept", "application/vnd.github+json")
        .set("X-GitHub-Api-Version", "2022-11-28")
        .call();

    let response = match resp {
        Ok(r) => r,
        Err(ureq::Error::Status(403 | 429, _)) => {
            return Err("GitHub API rate limit exceeded. Please try again in a few minutes.".into());
        }
        Err(ureq::Error::Status(404, _)) => {
            return Err(format!(
                "No published releases found for {GITHUB_REPO} on GitHub."
            ));
        }
        Err(ureq::Error::Status(code, _)) => {
            return Err(format!("GitHub API returned HTTP {code}."));
        }
        Err(ureq::Error::Transport(t)) => {
            return Err(format!("Network error while checking for updates: {t}"));
        }
    };

    let gh: GhRelease = response
        .into_json()
        .map_err(|e| format!("Failed to parse GitHub release JSON: {e}"))?;

    let asset = select_platform_asset(&gh.assets);
    let html_url = if gh.html_url.is_empty() {
        RELEASES_PAGE_URL.to_string()
    } else {
        gh.html_url
    };

    Ok(ReleaseInfo {
        name: gh
            .name
            .filter(|n| !n.trim().is_empty())
            .unwrap_or_else(|| gh.tag_name.clone()),
        tag_name: gh.tag_name,
        html_url,
        body: gh.body.unwrap_or_default(),
        published_at: gh.published_at.unwrap_or_default(),
        asset,
    })
}

#[derive(Debug, Clone)]
pub enum UpdateProgress {
    Downloading { downloaded: u64, total: u64 },
    Stage(String),
    Log(String),
}

#[derive(Debug, Clone)]
pub struct UpdateOutcome {
    pub new_version: String,
    pub restart_exe: PathBuf,
}

/// Remove any leftover `.old` / `.new` launcher binaries from a previous self-update.
pub fn cleanup_old_binary() {
    let Ok(exe) = std::env::current_exe() else {
        return;
    };
    let old_path = append_ext(&exe, "old");
    if old_path.is_file() {
        let _ = fs::remove_file(&old_path);
    }
    if let Some(dir) = exe.parent() {
        let staging_new = dir.join(format!(".{}.update_new", launcher_binary_name()));
        if staging_new.is_file() {
            let _ = fs::remove_file(&staging_new);
        }
    }
}

/// Launch the updated launcher binary so the current process can exit.
pub fn restart_launcher(exe_path: &Path) -> Result<(), String> {
    let mut cmd = Command::new(exe_path);
    if let Some(parent) = exe_path.parent() {
        cmd.current_dir(parent);
    }
    cmd.spawn()
        .map(|_| ())
        .map_err(|e| format!("Failed to launch {}: {e}", exe_path.display()))
}

pub fn install_update(
    repo_dir: &Path,
    release: &ReleaseInfo,
    cancel: &AtomicBool,
    progress: &mut dyn FnMut(UpdateProgress),
) -> Result<UpdateOutcome, String> {
    if is_git_checkout(repo_dir) {
        install_git_update(repo_dir, release, cancel, progress)
    } else {
        install_release_archive(repo_dir, release, cancel, progress)
    }
}

fn install_release_archive(
    repo_dir: &Path,
    release: &ReleaseInfo,
    cancel: &AtomicBool,
    progress: &mut dyn FnMut(UpdateProgress),
) -> Result<UpdateOutcome, String> {
    let asset = release.asset.as_ref().ok_or_else(|| {
        format!(
            "No prebuilt release asset for this platform ({}-{}) was found in {}. Download manually from {}.",
            std::env::consts::OS,
            std::env::consts::ARCH,
            release.tag_name,
            release.html_url
        )
    })?;

    if !repo_dir.is_dir() {
        return Err(format!(
            "Installation directory does not exist: {}",
            repo_dir.display()
        ));
    }

    let tmp_dir = repo_dir.join(".dk2-update-tmp");
    if tmp_dir.exists() {
        let _ = fs::remove_dir_all(&tmp_dir);
    }
    fs::create_dir_all(&tmp_dir)
        .map_err(|e| format!("Cannot create temp update folder {}: {e}", tmp_dir.display()))?;

    let result = (|| -> Result<UpdateOutcome, String> {
        let archive_path = tmp_dir.join(&asset.name);
        progress(UpdateProgress::Log(format!(
            "=== Updating to {} ===\nDownloading {}...",
            release.tag_name, asset.download_url
        )));
        download_file(&asset.download_url, &archive_path, asset.size, cancel, progress)?;

        if cancel.load(Ordering::SeqCst) {
            return Err("Update cancelled by user.".into());
        }

        let stage_dir = tmp_dir.join("stage");
        fs::create_dir_all(&stage_dir)
            .map_err(|e| format!("Failed to create staging directory: {e}"))?;

        progress(UpdateProgress::Stage("Extracting release archive...".into()));
        progress(UpdateProgress::Log(format!(
            "Extracting {}...",
            asset.name
        )));
        extract_archive(&archive_path, &stage_dir)?;

        let stage_root = find_extracted_root(&stage_dir)?;
        progress(UpdateProgress::Stage("Installing updated files...".into()));
        progress(UpdateProgress::Log(format!(
            "Applying update into {}...",
            repo_dir.display()
        )));

        let backup_dir = tmp_dir.join("backup");
        fs::create_dir_all(&backup_dir)
            .map_err(|e| format!("Failed to create backup directory: {e}"))?;

        let restart_exe = apply_staged_release(&stage_root, repo_dir, &backup_dir, &release.tag_name)?;

        progress(UpdateProgress::Log(format!(
            "Successfully installed {}! Restart the launcher to use the updated binary.",
            release.tag_name
        )));

        Ok(UpdateOutcome {
            new_version: release.tag_name.clone(),
            restart_exe,
        })
    })();

    let _ = fs::remove_dir_all(&tmp_dir);
    result
}

fn download_file(
    url: &str,
    dest: &Path,
    expected_size: u64,
    cancel: &AtomicBool,
    progress: &mut dyn FnMut(UpdateProgress),
) -> Result<(), String> {
    let agent = build_http_agent(120);
    let resp = agent
        .get(url)
        .set("Accept", "application/octet-stream")
        .call()
        .map_err(|e| format!("Download request failed: {e}"))?;

    let total = resp
        .header("Content-Length")
        .and_then(|v| v.parse::<u64>().ok())
        .filter(|&n| n > 0)
        .unwrap_or(expected_size);

    let mut reader = resp.into_reader();
    let file =
        File::create(dest).map_err(|e| format!("Failed to create {}: {e}", dest.display()))?;
    let mut writer = BufWriter::new(file);

    let mut buf = [0u8; 64 * 1024];
    let mut downloaded: u64 = 0;
    let mut last_report = Instant::now();
    progress(UpdateProgress::Downloading { downloaded: 0, total });

    loop {
        if cancel.load(Ordering::SeqCst) {
            return Err("Download cancelled by user.".into());
        }
        let n = reader
            .read(&mut buf)
            .map_err(|e| format!("Error reading download stream: {e}"))?;
        if n == 0 {
            break;
        }
        writer
            .write_all(&buf[..n])
            .map_err(|e| format!("Error writing downloaded archive: {e}"))?;
        downloaded += n as u64;

        if last_report.elapsed() >= Duration::from_millis(60) {
            progress(UpdateProgress::Downloading { downloaded, total });
            last_report = Instant::now();
        }
    }

    writer
        .flush()
        .map_err(|e| format!("Failed to flush downloaded archive: {e}"))?;
    progress(UpdateProgress::Downloading { downloaded, total });

    if downloaded == 0 {
        return Err("Downloaded archive is empty.".into());
    }
    if total > 0 && downloaded != total {
        return Err(format!(
            "Incomplete download: received {downloaded} of {total} bytes."
        ));
    }
    Ok(())
}

fn sanitize_archive_path(raw: &Path) -> Result<PathBuf, String> {
    let mut clean = PathBuf::new();
    for comp in raw.components() {
        match comp {
            Component::Normal(part) => clean.push(part),
            Component::CurDir => {}
            Component::ParentDir | Component::RootDir | Component::Prefix(_) => {
                return Err(format!(
                    "Archive contains unsafe path: {}",
                    raw.display()
                ));
            }
        }
    }
    Ok(clean)
}

pub fn extract_archive(archive_path: &Path, dest_dir: &Path) -> Result<(), String> {
    let name_lower = archive_path
        .file_name()
        .map(|s| s.to_string_lossy().to_ascii_lowercase())
        .unwrap_or_default();

    if name_lower.ends_with(".tar.gz") || name_lower.ends_with(".tgz") {
        extract_tar_gz(archive_path, dest_dir)
    } else if name_lower.ends_with(".zip") {
        extract_zip(archive_path, dest_dir)
    } else {
        Err(format!("Unsupported archive format: {name_lower}"))
    }
}

fn extract_tar_gz(archive_path: &Path, dest_dir: &Path) -> Result<(), String> {
    let file =
        File::open(archive_path).map_err(|e| format!("Failed to open archive: {e}"))?;
    let decoder = GzDecoder::new(file);
    let mut archive = tar::Archive::new(decoder);

    let entries = archive
        .entries()
        .map_err(|e| format!("Failed to read tar entries: {e}"))?;

    for entry_res in entries {
        let mut entry = entry_res.map_err(|e| format!("Corrupt tar entry: {e}"))?;
        let raw_path = entry
            .path()
            .map_err(|e| format!("Invalid tar entry path: {e}"))?
            .into_owned();
        let rel = sanitize_archive_path(&raw_path)?;
        if rel.as_os_str().is_empty() {
            continue;
        }
        let target = dest_dir.join(&rel);
        let entry_type = entry.header().entry_type();

        if entry_type.is_dir() {
            fs::create_dir_all(&target)
                .map_err(|e| format!("Failed to create dir {}: {e}", target.display()))?;
        } else if entry_type.is_file() {
            if let Some(parent) = target.parent() {
                fs::create_dir_all(parent)
                    .map_err(|e| format!("Failed to create dir {}: {e}", parent.display()))?;
            }
            let mut out = File::create(&target)
                .map_err(|e| format!("Failed to create {}: {e}", target.display()))?;
            io::copy(&mut entry, &mut out)
                .map_err(|e| format!("Failed to extract {}: {e}", target.display()))?;
            #[cfg(unix)]
            if let Ok(mode) = entry.header().mode() {
                use std::os::unix::fs::PermissionsExt;
                let _ = fs::set_permissions(&target, fs::Permissions::from_mode(mode & 0o777));
            }
        }
    }
    Ok(())
}

fn extract_zip(archive_path: &Path, dest_dir: &Path) -> Result<(), String> {
    let file =
        File::open(archive_path).map_err(|e| format!("Failed to open zip archive: {e}"))?;
    let mut archive =
        zip::ZipArchive::new(file).map_err(|e| format!("Invalid zip archive: {e}"))?;

    for i in 0..archive.len() {
        let mut entry = archive
            .by_index(i)
            .map_err(|e| format!("Corrupt zip entry #{i}: {e}"))?;
        let enclosed = entry
            .enclosed_name()
            .ok_or_else(|| format!("Zip archive contains unsafe path: {}", entry.name()))?;
        let rel = sanitize_archive_path(&enclosed)?;
        if rel.as_os_str().is_empty() {
            continue;
        }
        let target = dest_dir.join(&rel);

        if entry.is_dir() {
            fs::create_dir_all(&target)
                .map_err(|e| format!("Failed to create dir {}: {e}", target.display()))?;
        } else {
            if let Some(parent) = target.parent() {
                fs::create_dir_all(parent)
                    .map_err(|e| format!("Failed to create dir {}: {e}", parent.display()))?;
            }
            let mut out = File::create(&target)
                .map_err(|e| format!("Failed to create {}: {e}", target.display()))?;
            io::copy(&mut entry, &mut out)
                .map_err(|e| format!("Failed to extract {}: {e}", target.display()))?;
            #[cfg(unix)]
            if let Some(mode) = entry.unix_mode() {
                use std::os::unix::fs::PermissionsExt;
                let _ = fs::set_permissions(&target, fs::Permissions::from_mode(mode & 0o777));
            }
        }
    }
    Ok(())
}

fn find_extracted_root(stage_dir: &Path) -> Result<PathBuf, String> {
    if is_valid_release_root(stage_dir) {
        return Ok(stage_dir.to_path_buf());
    }
    let mut subdirs = Vec::new();
    if let Ok(rd) = fs::read_dir(stage_dir) {
        for entry in rd.flatten() {
            if entry.path().is_dir() {
                subdirs.push(entry.path());
            }
        }
    }
    if subdirs.len() == 1 && is_valid_release_root(&subdirs[0]) {
        return Ok(subdirs.remove(0));
    }
    Err("Downloaded archive does not contain a valid dk2-recomp release (missing CMakeLists.txt or runtime/).".into())
}

fn is_valid_release_root(dir: &Path) -> bool {
    dir.join("CMakeLists.txt").is_file() && dir.join("runtime").is_dir()
}

fn apply_staged_release(
    stage_root: &Path,
    repo_dir: &Path,
    backup_dir: &Path,
    new_tag: &str,
) -> Result<PathBuf, String> {
    let launcher_name = launcher_binary_name();
    let lifter_name = lifter_binary_name();
    let mut staged_launcher: Option<PathBuf> = None;
    let mut moved_backups: Vec<(PathBuf, PathBuf)> = Vec::new();

    let entries = fs::read_dir(stage_root)
        .map_err(|e| format!("Failed to read staged release directory: {e}"))?;

    let apply_res: Result<(), String> = (|| {
        for entry_res in entries {
            let entry = entry_res.map_err(|e| format!("Failed to read staged entry: {e}"))?;
            let file_name = entry.file_name();
            let name_str = file_name.to_string_lossy();

            if name_str == ".git" {
                continue;
            }
            if name_str.eq_ignore_ascii_case(launcher_name) {
                staged_launcher = Some(entry.path());
                continue;
            }

            let src = entry.path();
            let dst = repo_dir.join(&file_name);
            let bkp = backup_dir.join(&file_name);

            if dst.exists() {
                move_path(&dst, &bkp).map_err(|e| {
                    format!("Failed to back up {}: {e}", dst.display())
                })?;
                moved_backups.push((bkp.clone(), dst.clone()));
            }

            move_path(&src, &dst)
                .map_err(|e| format!("Failed to install {}: {e}", dst.display()))?;

            if name_str.eq_ignore_ascii_case(lifter_name) {
                set_executable(&dst);
            }
        }

        // Stamp VERSION file so the installation directory records the exact installed release tag.
        let version_file = repo_dir.join("VERSION");
        fs::write(&version_file, format!("{new_tag}\n"))
            .map_err(|e| format!("Failed to write {}: {e}", version_file.display()))?;

        Ok(())
    })();

    if let Err(err) = apply_res {
        // Best-effort rollback of backed-up items.
        for (bkp, dst) in moved_backups.into_iter().rev() {
            if dst.is_dir() {
                let _ = fs::remove_dir_all(&dst);
            } else if dst.exists() {
                let _ = fs::remove_file(&dst);
            }
            let _ = move_path(&bkp, &dst);
        }
        return Err(err);
    }

    let current_exe = std::env::current_exe().unwrap_or_else(|_| repo_dir.join(launcher_name));
    let mut restart_exe = current_exe.clone();

    if let Some(new_launcher) = staged_launcher {
        replace_running_binary(&new_launcher, &current_exe)?;

        let repo_launcher = repo_dir.join(launcher_name);
        let same_target = match (fs::canonicalize(&current_exe), fs::canonicalize(&repo_launcher)) {
            (Ok(a), Ok(b)) => a == b,
            _ => current_exe == repo_launcher,
        };
        if !same_target {
            replace_running_binary(&new_launcher, &repo_launcher)?;
            restart_exe = repo_launcher;
        }
    }

    Ok(restart_exe)
}

fn replace_running_binary(src: &Path, target: &Path) -> Result<(), String> {
    if let Some(parent) = target.parent() {
        let _ = fs::create_dir_all(parent);
    }

    #[cfg(target_os = "windows")]
    {
        let old_path = append_ext(target, "old");
        if old_path.exists() {
            let _ = fs::remove_file(&old_path);
        }
        let renamed_existing = if target.exists() {
            fs::rename(target, &old_path).map_err(|e| {
                format!(
                    "Failed to move running binary {} -> {}: {e}",
                    target.display(),
                    old_path.display()
                )
            })?;
            true
        } else {
            false
        };

        if let Err(e) = fs::copy(src, target) {
            if renamed_existing {
                let _ = fs::rename(&old_path, target);
            }
            return Err(format!(
                "Failed to copy new launcher binary to {}: {e}",
                target.display()
            ));
        }
        Ok(())
    }

    #[cfg(not(target_os = "windows"))]
    {
        let parent = target
            .parent()
            .ok_or_else(|| format!("Invalid executable path: {}", target.display()))?;
        let staging = parent.join(format!(".{}.update_new", launcher_binary_name()));
        fs::copy(src, &staging).map_err(|e| {
            format!(
                "Failed to stage new launcher binary at {}: {e}",
                staging.display()
            )
        })?;
        set_executable(&staging);
        fs::rename(&staging, target).map_err(|e| {
            let _ = fs::remove_file(&staging);
            format!(
                "Failed to replace launcher binary at {}: {e}",
                target.display()
            )
        })?;
        Ok(())
    }
}

fn install_git_update(
    repo_dir: &Path,
    release: &ReleaseInfo,
    cancel: &AtomicBool,
    progress: &mut dyn FnMut(UpdateProgress),
) -> Result<UpdateOutcome, String> {
    progress(UpdateProgress::Stage("Checking git working tree...".into()));
    progress(UpdateProgress::Log(format!(
        "=== Git Update to {} ===",
        release.tag_name
    )));

    let status_out = run_cmd_capture("git", &["status", "--porcelain"], repo_dir, &[])?;
    if !status_out.trim().is_empty() {
        return Err(
            "Git working tree has uncommitted changes. Commit or stash your changes before updating."
                .into(),
        );
    }

    if cancel.load(Ordering::SeqCst) {
        return Err("Update cancelled by user.".into());
    }

    progress(UpdateProgress::Stage("Fetching tags from GitHub...".into()));
    progress(UpdateProgress::Log("$ git fetch --tags origin".into()));
    run_cmd_capture("git", &["fetch", "--tags", "origin"], repo_dir, &[])?;

    if cancel.load(Ordering::SeqCst) {
        return Err("Update cancelled by user.".into());
    }

    let tag = &release.tag_name;
    let on_branch = Command::new("git")
        .args(["symbolic-ref", "--short", "HEAD"])
        .current_dir(repo_dir)
        .output()
        .ok()
        .filter(|o| o.status.success())
        .map(|o| String::from_utf8_lossy(&o.stdout).trim().to_string())
        .filter(|s| !s.is_empty());

    let can_ff = on_branch.is_some()
        && Command::new("git")
            .args(["merge-base", "--is-ancestor", "HEAD", tag])
            .current_dir(repo_dir)
            .status()
            .map(|s| s.success())
            .unwrap_or(false);

    progress(UpdateProgress::Stage(format!("Switching to {tag}...")));
    if can_ff {
        progress(UpdateProgress::Log(format!("$ git merge --ff-only {tag}")));
        run_cmd_capture("git", &["merge", "--ff-only", tag], repo_dir, &[])?;
    } else {
        progress(UpdateProgress::Log(format!("$ git checkout {tag}")));
        run_cmd_capture("git", &["checkout", tag], repo_dir, &[])?;
    }

    let lifter_dir = repo_dir.join("tools").join("dk2-lifter");
    if lifter_dir.join("Cargo.toml").is_file() {
        progress(UpdateProgress::Stage("Rebuilding dk2-lifter...".into()));
        progress(UpdateProgress::Log(
            "$ cargo build --release (tools/dk2-lifter)".into(),
        ));
        run_cmd_capture("cargo", &["build", "--release"], &lifter_dir, &[])?;
    }

    let launcher_dir = repo_dir.join("tools").join("dk2-launcher");
    let current_exe = std::env::current_exe().unwrap_or_else(|_| {
        launcher_dir
            .join("target")
            .join("release")
            .join(launcher_binary_name())
    });

    if launcher_dir.join("Cargo.toml").is_file() {
        progress(UpdateProgress::Stage("Rebuilding dk2-launcher...".into()));
        progress(UpdateProgress::Log(
            "$ cargo build --release (tools/dk2-launcher)".into(),
        ));

        #[cfg(target_os = "windows")]
        let renamed_self = {
            let target_bin = launcher_dir
                .join("target")
                .join("release")
                .join(launcher_binary_name());
            let is_same = fs::canonicalize(&current_exe).ok() == fs::canonicalize(&target_bin).ok();
            if is_same && target_bin.is_file() {
                let old_path = append_ext(&target_bin, "old");
                let _ = fs::remove_file(&old_path);
                if fs::rename(&target_bin, &old_path).is_ok() {
                    Some((target_bin, old_path))
                } else {
                    None
                }
            } else {
                None
            }
        };

        let build_res = run_cmd_capture(
            "cargo",
            &["build", "--release"],
            &launcher_dir,
            &[("DK2_RELEASE_TAG", tag.as_str())],
        );

        #[cfg(target_os = "windows")]
        if build_res.is_err() {
            if let Some((target_bin, old_path)) = renamed_self {
                let _ = fs::rename(&old_path, &target_bin);
            }
        }

        build_res?;
    }

    let built_launcher = launcher_dir
        .join("target")
        .join("release")
        .join(launcher_binary_name());
    let restart_exe = if built_launcher.is_file() {
        built_launcher
    } else {
        current_exe
    };

    progress(UpdateProgress::Log(format!(
        "Git repository updated to {tag} and tools rebuilt!"
    )));

    Ok(UpdateOutcome {
        new_version: tag.clone(),
        restart_exe,
    })
}

fn run_cmd_capture(
    program: &str,
    args: &[&str],
    cwd: &Path,
    env: &[(&str, &str)],
) -> Result<String, String> {
    let mut cmd = Command::new(program);
    cmd.args(args).current_dir(cwd);
    for (k, v) in env {
        cmd.env(k, v);
    }
    let output = cmd
        .output()
        .map_err(|e| format!("Failed to start '{program}': {e}"))?;
    let stdout = String::from_utf8_lossy(&output.stdout).into_owned();
    if output.status.success() {
        return Ok(stdout);
    }
    let stderr = String::from_utf8_lossy(&output.stderr);
    let tail: Vec<&str> = stderr
        .lines()
        .chain(stdout.lines())
        .filter(|l| !l.trim().is_empty())
        .rev()
        .take(8)
        .collect();
    let msg = tail.into_iter().rev().collect::<Vec<_>>().join("\n");
    Err(format!("'{program} {}' failed: {msg}", args.join(" ")))
}

fn move_path(src: &Path, dst: &Path) -> io::Result<()> {
    match fs::rename(src, dst) {
        Ok(()) => Ok(()),
        Err(_) => {
            if src.is_dir() {
                copy_dir_recursive(src, dst)?;
                fs::remove_dir_all(src)?;
            } else {
                fs::copy(src, dst)?;
                fs::remove_file(src)?;
            }
            Ok(())
        }
    }
}

fn copy_dir_recursive(src: &Path, dst: &Path) -> io::Result<()> {
    fs::create_dir_all(dst)?;
    for entry in fs::read_dir(src)? {
        let entry = entry?;
        let s = entry.path();
        let d = dst.join(entry.file_name());
        if s.is_dir() {
            copy_dir_recursive(&s, &d)?;
        } else {
            fs::copy(&s, &d)?;
            #[cfg(unix)]
            if let Ok(meta) = fs::metadata(&s) {
                let _ = fs::set_permissions(&d, meta.permissions());
            }
        }
    }
    Ok(())
}

fn append_ext(path: &Path, ext: &str) -> PathBuf {
    let mut os = path.as_os_str().to_os_string();
    os.push(".");
    os.push(ext);
    PathBuf::from(os)
}

#[cfg(unix)]
fn set_executable(path: &Path) {
    use std::os::unix::fs::PermissionsExt;
    if let Ok(meta) = fs::metadata(path) {
        let mut perms = meta.permissions();
        perms.set_mode(perms.mode() | 0o755);
        let _ = fs::set_permissions(path, perms);
    }
}

#[cfg(not(unix))]
fn set_executable(_path: &Path) {}

pub fn format_bytes(bytes: u64) -> String {
    const KB: f64 = 1024.0;
    const MB: f64 = 1024.0 * 1024.0;
    if bytes as f64 >= MB {
        format!("{:.1} MB", bytes as f64 / MB)
    } else if bytes as f64 >= KB {
        format!("{:.0} KB", bytes as f64 / KB)
    } else {
        format!("{bytes} B")
    }
}

#[derive(Debug, Clone)]
pub enum UpdateState {
    Idle,
    Checking {
        silent: bool,
    },
    UpToDate {
        latest: ReleaseInfo,
        comparison: UpdateComparison,
        silent: bool,
    },
    Available {
        latest: ReleaseInfo,
    },
    Downloading {
        latest: ReleaseInfo,
        downloaded: u64,
        total: u64,
    },
    Installing {
        latest: ReleaseInfo,
        stage: String,
    },
    Done {
        new_version: String,
        restart_exe: PathBuf,
    },
    Error {
        message: String,
        silent: bool,
    },
}

enum WorkerMsg {
    Checked {
        silent: bool,
        result: Result<ReleaseInfo, String>,
    },
    Progress(UpdateProgress),
    Installed(Result<UpdateOutcome, String>),
}

pub struct UpdateManager {
    pub state: UpdateState,
    pub dismissed: bool,
    pub show_notes: bool,
    rx: Option<Receiver<WorkerMsg>>,
    cancel_flag: Arc<AtomicBool>,
    active_release: Option<ReleaseInfo>,
    current_version_snapshot: String,
}

impl Default for UpdateManager {
    fn default() -> Self {
        Self {
            state: UpdateState::Idle,
            dismissed: false,
            show_notes: false,
            rx: None,
            cancel_flag: Arc::new(AtomicBool::new(false)),
            active_release: None,
            current_version_snapshot: CURRENT_VERSION.to_string(),
        }
    }
}

impl UpdateManager {
    pub fn is_busy(&self) -> bool {
        matches!(
            self.state,
            UpdateState::Checking { .. }
                | UpdateState::Downloading { .. }
                | UpdateState::Installing { .. }
        )
    }

    pub fn is_installing(&self) -> bool {
        matches!(
            self.state,
            UpdateState::Downloading { .. } | UpdateState::Installing { .. }
        )
    }

    pub fn available_release(&self) -> Option<&ReleaseInfo> {
        match &self.state {
            UpdateState::Available { latest } => Some(latest),
            _ => None,
        }
    }

    pub fn check_for_updates(&mut self, repo_dir: &Path, silent: bool) {
        if self.is_busy() {
            return;
        }
        self.dismissed = false;
        self.current_version_snapshot = installed_version(repo_dir);
        self.state = UpdateState::Checking { silent };

        let (tx, rx) = mpsc::channel();
        self.rx = Some(rx);

        thread::spawn(move || {
            let result = fetch_latest_release();
            let _ = tx.send(WorkerMsg::Checked { silent, result });
        });
    }

    pub fn start_update(&mut self, repo_dir: PathBuf, release: ReleaseInfo) {
        if self.is_busy() {
            return;
        }
        self.dismissed = false;
        self.cancel_flag.store(false, Ordering::SeqCst);
        self.active_release = Some(release.clone());
        self.state = UpdateState::Downloading {
            latest: release.clone(),
            downloaded: 0,
            total: release.asset.as_ref().map(|a| a.size).unwrap_or(0),
        };

        let (tx, rx) = mpsc::channel();
        self.rx = Some(rx);
        let cancel = Arc::clone(&self.cancel_flag);

        thread::spawn(move || {
            let mut on_progress = |p: UpdateProgress| {
                let _ = tx.send(WorkerMsg::Progress(p));
            };
            let res = install_update(&repo_dir, &release, &cancel, &mut on_progress);
            let _ = tx.send(WorkerMsg::Installed(res));
        });
    }

    pub fn cancel(&self) {
        self.cancel_flag.store(true, Ordering::SeqCst);
    }

    /// Polls background update messages. Returns `(log_lines, completed_update)`.
    pub fn poll(&mut self) -> (Vec<String>, bool) {
        let mut logs = Vec::new();
        let mut completed_update = false;

        let Some(rx) = self.rx.as_ref() else {
            return (logs, false);
        };

        let mut drained = Vec::new();
        while let Ok(msg) = rx.try_recv() {
            drained.push(msg);
        }

        for msg in drained {
            match msg {
                WorkerMsg::Checked { silent, result } => match result {
                    Ok(latest) => {
                        let cmp = compare_versions(&self.current_version_snapshot, &latest.tag_name);
                        match cmp {
                            UpdateComparison::UpdateAvailable => {
                                logs.push(format!(
                                    "[update] New release available: {} (current: {})",
                                    latest.tag_name, self.current_version_snapshot
                                ));
                                self.state = UpdateState::Available { latest };
                                self.dismissed = false;
                            }
                            UpdateComparison::UpToDate
                            | UpdateComparison::Ahead
                            | UpdateComparison::Unknown => {
                                if !silent {
                                    logs.push(format!(
                                        "[update] Already up to date (current: {}, latest release: {}).",
                                        self.current_version_snapshot, latest.tag_name
                                    ));
                                }
                                self.state = UpdateState::UpToDate {
                                    latest,
                                    comparison: cmp,
                                    silent,
                                };
                            }
                        }
                    }
                    Err(e) => {
                        logs.push(format!("[update] {e}"));
                        self.state = UpdateState::Error { message: e, silent };
                    }
                },
                WorkerMsg::Progress(p) => match p {
                    UpdateProgress::Downloading { downloaded, total } => {
                        if let Some(latest) = self.active_release.clone() {
                            self.state = UpdateState::Downloading {
                                latest,
                                downloaded,
                                total,
                            };
                        }
                    }
                    UpdateProgress::Stage(stage) => {
                        if let Some(latest) = self.active_release.clone() {
                            self.state = UpdateState::Installing { latest, stage };
                        }
                    }
                    UpdateProgress::Log(line) => {
                        logs.push(line);
                    }
                },
                WorkerMsg::Installed(res) => match res {
                    Ok(outcome) => {
                        completed_update = true;
                        self.state = UpdateState::Done {
                            new_version: outcome.new_version,
                            restart_exe: outcome.restart_exe,
                        };
                    }
                    Err(e) => {
                        logs.push(format!("[error] Update failed: {e}"));
                        self.state = UpdateState::Error {
                            message: e,
                            silent: false,
                        };
                    }
                },
            }
        }

        (logs, completed_update)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use flate2::write::GzEncoder;
    use flate2::Compression;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn unique_temp_dir(prefix: &str) -> PathBuf {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = std::env::temp_dir().join(format!("{prefix}_{}_{nanos}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn test_parse_and_compare_versions() {
        assert_eq!(
            compare_versions("v0.1.5", "v0.1.6"),
            UpdateComparison::UpdateAvailable
        );
        assert_eq!(
            compare_versions("v0.1.5", "v0.1.5"),
            UpdateComparison::UpToDate
        );
        assert_eq!(
            compare_versions("0.1.5", "v0.1.5"),
            UpdateComparison::UpToDate
        );
        assert_eq!(
            compare_versions("v0.1.9", "v0.1.10"),
            UpdateComparison::UpdateAvailable
        );
        assert_eq!(
            compare_versions("v0.1.10", "v0.1.9"),
            UpdateComparison::Ahead
        );
        assert_eq!(
            compare_versions("v0.1.5-3-gd403c9d", "v0.1.5"),
            UpdateComparison::Ahead
        );
        assert_eq!(
            compare_versions("v0.1.5-3-gd403c9d", "v0.1.6"),
            UpdateComparison::UpdateAvailable
        );
        assert_eq!(
            compare_versions("v0.1.6-rc.1", "v0.1.6"),
            UpdateComparison::UpdateAvailable
        );
        assert_eq!(
            compare_versions("v0.1.6", "v0.1.6-rc.1"),
            UpdateComparison::Ahead
        );
        assert_eq!(
            compare_versions("d403c9d", "v0.1.5"),
            UpdateComparison::Unknown
        );
    }

    #[test]
    fn test_sanitize_archive_path_rejects_traversal() {
        assert!(sanitize_archive_path(Path::new("../evil.txt")).is_err());
        assert!(sanitize_archive_path(Path::new("runtime/../../evil.txt")).is_err());
        assert!(sanitize_archive_path(Path::new("/etc/passwd")).is_err());
        assert_eq!(
            sanitize_archive_path(Path::new("./runtime/src/main.c")).unwrap(),
            PathBuf::from("runtime/src/main.c")
        );
    }

    #[test]
    fn test_extract_and_apply_tar_gz_preserves_user_dirs() {
        let root = unique_temp_dir("dk2_upd_tar");
        let install_dir = root.join("install");
        let stage_dir = root.join("stage");
        let backup_dir = root.join("backup");
        fs::create_dir_all(install_dir.join("runtime/shaders")).unwrap();
        fs::create_dir_all(install_dir.join("generated")).unwrap();
        fs::create_dir_all(install_dir.join("textures/replace")).unwrap();
        fs::write(install_dir.join("CMakeLists.txt"), "old cmake").unwrap();
        fs::write(install_dir.join("runtime/old_removed.c"), "obsolete").unwrap();
        fs::write(install_dir.join("generated/recomp_tables.c"), "keep me").unwrap();
        fs::write(install_dir.join("textures/replace/custom.png"), "keep tex").unwrap();

        // Build a synthetic release .tar.gz archive.
        let tar_path = root.join("dk2-recomp-Linux-x64.tar.gz");
        {
            let f = File::create(&tar_path).unwrap();
            let enc = GzEncoder::new(f, Compression::default());
            let mut builder = tar::Builder::new(enc);

            let mut add_bytes = |name: &str, data: &[u8]| {
                let mut hdr = tar::Header::new_gnu();
                hdr.set_size(data.len() as u64);
                hdr.set_mode(0o644);
                hdr.set_cksum();
                builder.append_data(&mut hdr, name, data).unwrap();
            };

            add_bytes("CMakeLists.txt", b"new cmake v0.2.0");
            add_bytes("runtime/src/main.c", b"// new runtime");
            add_bytes("runtime/shaders/dk2.vert", b"// new vert");
            add_bytes("README.md", b"# Updated");
            builder.finish().unwrap();
        }

        fs::create_dir_all(&stage_dir).unwrap();
        fs::create_dir_all(&backup_dir).unwrap();
        extract_archive(&tar_path, &stage_dir).unwrap();
        let extracted_root = find_extracted_root(&stage_dir).unwrap();
        apply_staged_release(&extracted_root, &install_dir, &backup_dir, "v0.2.0").unwrap();

        assert_eq!(
            fs::read_to_string(install_dir.join("CMakeLists.txt")).unwrap(),
            "new cmake v0.2.0"
        );
        assert_eq!(
            fs::read_to_string(install_dir.join("runtime/src/main.c")).unwrap(),
            "// new runtime"
        );
        assert!(!install_dir.join("runtime/old_removed.c").exists());
        assert_eq!(
            fs::read_to_string(install_dir.join("generated/recomp_tables.c")).unwrap(),
            "keep me"
        );
        assert_eq!(
            fs::read_to_string(install_dir.join("textures/replace/custom.png")).unwrap(),
            "keep tex"
        );
        assert_eq!(
            fs::read_to_string(install_dir.join("VERSION")).unwrap().trim(),
            "v0.2.0"
        );

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn test_extract_zip_archive() {
        let root = unique_temp_dir("dk2_upd_zip");
        let zip_path = root.join("dk2-recomp-Windows-x64.zip");
        let stage_dir = root.join("stage");
        fs::create_dir_all(&stage_dir).unwrap();

        {
            let f = File::create(&zip_path).unwrap();
            let mut zw = zip::ZipWriter::new(f);
            let opts = zip::write::SimpleFileOptions::default()
                .compression_method(zip::CompressionMethod::Deflated);
            zw.start_file("CMakeLists.txt", opts).unwrap();
            zw.write_all(b"zip cmake").unwrap();
            zw.start_file("runtime/shaders/dk2.vert", opts).unwrap();
            zw.write_all(b"zip vert").unwrap();
            zw.finish().unwrap();
        }

        extract_archive(&zip_path, &stage_dir).unwrap();
        let extracted_root = find_extracted_root(&stage_dir).unwrap();
        assert_eq!(
            fs::read_to_string(extracted_root.join("CMakeLists.txt")).unwrap(),
            "zip cmake"
        );
        assert_eq!(
            fs::read_to_string(extracted_root.join("runtime/shaders/dk2.vert")).unwrap(),
            "zip vert"
        );

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn test_replace_running_binary_and_version_file() {
        let root = unique_temp_dir("dk2_upd_bin");
        let existing = root.join(launcher_binary_name());
        let incoming = root.join("incoming_bin");
        fs::write(&existing, b"old-binary").unwrap();
        fs::write(&incoming, b"new-binary-v2").unwrap();

        replace_running_binary(&incoming, &existing).unwrap();
        assert_eq!(fs::read(&existing).unwrap(), b"new-binary-v2");

        // Verify installed_version prefers a newer VERSION file in non-git release dir.
        fs::write(root.join("VERSION"), "v99.0.0\n").unwrap();
        assert_eq!(installed_version(&root), "v99.0.0");

        let _ = fs::remove_dir_all(&root);
    }
}
