use std::path::Path;
use std::process::Command;

fn main() {
    println!("cargo:rerun-if-env-changed=DK2_RELEASE_TAG");

    let git_head = Path::new("../../.git/HEAD");
    if git_head.is_file() {
        println!("cargo:rerun-if-changed=../../.git/HEAD");
        if let Ok(head_contents) = std::fs::read_to_string(git_head) {
            if let Some(ref_path) = head_contents.trim().strip_prefix("ref: ") {
                let full_ref = format!("../../.git/{ref_path}");
                if Path::new(&full_ref).is_file() {
                    println!("cargo:rerun-if-changed={full_ref}");
                }
            }
        }
        let packed_refs = Path::new("../../.git/packed-refs");
        if packed_refs.is_file() {
            println!("cargo:rerun-if-changed=../../.git/packed-refs");
        }
    }

    let version = resolve_version();
    println!("cargo:rustc-env=DK2_LAUNCHER_VERSION={version}");
}

fn resolve_version() -> String {
    if let Ok(tag) = std::env::var("DK2_RELEASE_TAG") {
        let trimmed = tag.trim();
        if !trimmed.is_empty() {
            return trimmed.to_string();
        }
    }

    if let Ok(output) = Command::new("git")
        .args(["describe", "--tags", "--always"])
        .output()
    {
        if output.status.success() {
            let desc = String::from_utf8_lossy(&output.stdout).trim().to_string();
            if !desc.is_empty() {
                return desc;
            }
        }
    }

    format!("v{}", env!("CARGO_PKG_VERSION"))
}
