#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod checks;
mod cli;
mod config;
mod runner;

use checks::{find_lifter_binary, recomp_binary_name, ProjectStatus};
use config::{
    detect_game_dir, detect_repo_root, is_repo_root, LauncherConfig, Renderer, RESOLUTION_PRESETS,
};
use eframe::egui;
use runner::{RunnerMsg, StepCmd, TaskRunner};
use std::path::PathBuf;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum Tab {
    Play,
    Options,
    Console,
}

struct Dk2LauncherApp {
    cfg: LauncherConfig,
    status: ProjectStatus,
    runner: TaskRunner,
    tab: Tab,
    logs: Vec<String>,
    last_banner: Option<(bool, String)>,
    auto_scroll: bool,
}

impl Dk2LauncherApp {
    fn new(cc: &eframe::CreationContext<'_>) -> Self {
        apply_dk2_style(&cc.egui_ctx);
        let cfg = LauncherConfig::load();
        let status = ProjectStatus::refresh(&cfg.repo_dir, &cfg.game_dir);
        Self {
            cfg,
            status,
            runner: TaskRunner::default(),
            tab: Tab::Play,
            logs: vec![
                "Welcome to the Dungeon Keeper 2 Recomp Launcher.".into(),
                "Select your DK2 installation folder, click 'Build Everything' once, then hit Play!".into(),
            ],
            last_banner: None,
            auto_scroll: true,
        }
    }

    fn refresh_status(&mut self) {
        if !is_repo_root(std::path::Path::new(&self.cfg.repo_dir)) {
            if let Some(root) = detect_repo_root() {
                self.cfg.repo_dir = root.to_string_lossy().into_owned();
            }
        }
        self.status = ProjectStatus::refresh(&self.cfg.repo_dir, &self.cfg.game_dir);
    }

    fn build_lift_step(&self) -> Option<StepCmd> {
        let exe = self.status.exe_path.as_ref()?;
        let repo = PathBuf::from(&self.cfg.repo_dir);
        let out_dir = repo.join("generated").to_string_lossy().into_owned();
        if let Some(lifter) = find_lifter_binary(&self.cfg.repo_dir) {
            Some(StepCmd {
                label: "Lift DKII.EXE to C11".into(),
                program: lifter.to_string_lossy().into_owned(),
                args: vec!["--input".into(), exe.clone(), "--out".into(), out_dir],
                cwd: repo,
                env: vec![],
            })
        } else {
            Some(StepCmd {
                label: "Lift DKII.EXE to C11".into(),
                program: "cargo".into(),
                args: vec![
                    "run".into(),
                    "--release".into(),
                    "--".into(),
                    "--input".into(),
                    exe.clone(),
                    "--out".into(),
                    out_dir,
                ],
                cwd: repo.join("tools").join("dk2-lifter"),
                env: vec![],
            })
        }
    }

    fn build_cmake_steps(&self) -> Vec<StepCmd> {
        let repo = PathBuf::from(&self.cfg.repo_dir);
        let compiler = if self.cfg.use_clang && self.status.has_clang {
            ("clang", "clang++")
        } else if self.status.has_gcc {
            ("gcc", "g++")
        } else {
            ("cc", "c++")
        };

        let jobs = std::thread::available_parallelism()
            .map(|n| n.get())
            .unwrap_or(4);

        vec![
            StepCmd {
                label: "Configure CMake (Ninja)".into(),
                program: "cmake".into(),
                args: vec![
                    "-B".into(),
                    "build".into(),
                    "-G".into(),
                    "Ninja".into(),
                    format!("-DCMAKE_C_COMPILER={}", compiler.0),
                    format!("-DCMAKE_CXX_COMPILER={}", compiler.1),
                    format!("-DCMAKE_BUILD_TYPE={}", self.cfg.build_type),
                ],
                cwd: repo.clone(),
                env: vec![],
            },
            StepCmd {
                label: format!("Compile dk2_recomp (-j{jobs})"),
                program: "cmake".into(),
                args: vec![
                    "--build".into(),
                    "build".into(),
                    format!("-j{jobs}"),
                ],
                cwd: repo,
                env: vec![],
            },
        ]
    }

    fn start_build_all(&mut self, force_lift: bool) {
        self.cfg.save();
        let mut steps = Vec::new();
        if force_lift || !self.status.lifted_ok {
            if let Some(lift) = self.build_lift_step() {
                steps.push(lift);
            } else {
                self.last_banner = Some((
                    false,
                    "DKII.EXE not found. Please select your Dungeon Keeper 2 folder first.".into(),
                ));
                return;
            }
        }
        steps.extend(self.build_cmake_steps());
        self.last_banner = None;
        self.tab = Tab::Console;
        self.runner.start_pipeline(steps);
    }

    fn start_lift_only(&mut self) {
        self.cfg.save();
        if let Some(lift) = self.build_lift_step() {
            self.last_banner = None;
            self.tab = Tab::Console;
            self.runner.start_pipeline(vec![lift]);
        } else {
            self.last_banner = Some((false, "DKII.EXE not found in Game Directory.".into()));
        }
    }

    fn start_compile_only(&mut self) {
        self.cfg.save();
        if !self.status.lifted_ok {
            self.last_banner = Some((
                false,
                "generated/recomp_tables.c missing — run Lift DKII.EXE first.".into(),
            ));
            return;
        }
        let steps = self.build_cmake_steps();
        self.last_banner = None;
        self.tab = Tab::Console;
        self.runner.start_pipeline(steps);
    }

    fn launch_game(&mut self) {
        self.cfg.save();
        let repo = PathBuf::from(&self.cfg.repo_dir);
        let bin = repo.join("build").join(recomp_binary_name());
        if !bin.is_file() {
            self.last_banner = Some((
                false,
                "Binary not built yet. Click 'Build Everything' first.".into(),
            ));
            return;
        }
        let mut args = vec![
            match self.cfg.renderer {
                Renderer::Vulkan => "--vulkan".into(),
                Renderer::OpenGL => "--opengl".into(),
            },
            "--game-dir".into(),
            self.cfg.game_dir.clone(),
        ];
        if self.cfg.skip_movies {
            args.push("-nomovies".into());
        }

        let step = StepCmd {
            label: "Running Dungeon Keeper 2".into(),
            program: bin.to_string_lossy().into_owned(),
            args,
            cwd: repo,
            env: self.cfg.env_pairs(),
        };
        self.last_banner = None;
        self.runner.start_pipeline(vec![step]);
    }

    fn ui_header(&mut self, ui: &mut egui::Ui) {
        ui.horizontal(|ui| {
            ui.vertical(|ui| {
                ui.label(
                    egui::RichText::new("DUNGEON KEEPER 2 — RECOMP LAUNCHER")
                        .size(20.0)
                        .strong()
                        .color(egui::Color32::from_rgb(242, 178, 68)),
                );
                ui.label(
                    egui::RichText::new(
                        "Static x86-to-C11 Recompiler  •  Vulkan / Ray Tracing / Path Tracing",
                    )
                    .size(12.0)
                    .color(egui::Color32::from_rgb(175, 162, 148)),
                );
            });
            ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                if self.runner.is_running() {
                    if ui
                        .add(
                            egui::Button::new(
                                egui::RichText::new("■ Stop").strong().color(egui::Color32::WHITE),
                            )
                            .fill(egui::Color32::from_rgb(155, 36, 30)),
                        )
                        .clicked()
                    {
                        self.runner.stop();
                    }
                    ui.spinner();
                    ui.label(
                        egui::RichText::new(&self.runner.current_label)
                            .color(egui::Color32::from_rgb(245, 195, 95)),
                    );
                } else {
                    if ui.button("↻ Refresh Status").clicked() {
                        self.refresh_status();
                    }
                }
            });
        });

        ui.add_space(6.0);
        ui.horizontal(|ui| {
            ui.selectable_value(&mut self.tab, Tab::Play, "⚔ Setup & Play");
            ui.selectable_value(&mut self.tab, Tab::Options, "⚙ Graphics & Options");
            ui.selectable_value(&mut self.tab, Tab::Console, "🖥 Build & Console");
        });
        ui.separator();

        if let Some((ok, msg)) = &self.last_banner {
            let color = if *ok {
                egui::Color32::from_rgb(120, 220, 130)
            } else {
                egui::Color32::from_rgb(245, 110, 95)
            };
            ui.horizontal(|ui| {
                ui.label(egui::RichText::new(if *ok { "✔" } else { "✖" }).color(color).strong());
                ui.label(egui::RichText::new(msg).color(color));
            });
            ui.add_space(4.0);
        }
    }

    fn ui_play_tab(&mut self, ui: &mut egui::Ui) {
        let busy = self.runner.is_running();

        full_width_group(ui, |ui| {
            ui.label(
                egui::RichText::new(if self.status.repo_ok {
                    "1. Game Folder"
                } else {
                    "1. Paths"
                })
                .strong()
                .color(egui::Color32::from_rgb(242, 178, 68)),
            );
            ui.add_space(4.0);

            ui.horizontal(|ui| {
                ui.label("DK2 Game Folder:");
                ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                    if ui
                        .add_enabled(!busy, egui::Button::new("Auto-Detect"))
                        .on_hover_text(
                            "Scan Steam libraries (libraryfolders.vdf), GOG, Heroic, and Wine",
                        )
                        .clicked()
                    {
                        if let Some(dir) = detect_game_dir() {
                            self.cfg.game_dir = dir.to_string_lossy().into_owned();
                            self.cfg.save();
                            self.refresh_status();
                            self.last_banner = Some((
                                true,
                                format!("Auto-detected DK2 at {}", self.cfg.game_dir),
                            ));
                        } else {
                            self.last_banner = Some((
                                false,
                                "Could not auto-detect Dungeon Keeper 2 in Steam/GOG libraries."
                                    .into(),
                            ));
                        }
                    }
                    if ui.add_enabled(!busy, egui::Button::new("Browse...")).clicked() {
                        if let Some(dir) = rfd::FileDialog::new()
                            .set_title("Select Dungeon Keeper 2 Installation Folder")
                            .pick_folder()
                        {
                            self.cfg.game_dir = dir.to_string_lossy().into_owned();
                            self.cfg.save();
                            self.refresh_status();
                        }
                    }
                    let w = ui.available_width().max(120.0);
                    let r1 = ui.add_sized(
                        [w, 24.0],
                        egui::TextEdit::singleline(&mut self.cfg.game_dir).hint_text(
                            "/path/to/Dungeon Keeper 2 (containing DKII.EXE and Data/)",
                        ),
                    );
                    if r1.changed() {
                        self.cfg.save();
                        self.refresh_status();
                    }
                });
            });

            if !self.status.repo_ok {
                ui.add_space(4.0);
                ui.horizontal(|ui| {
                    ui.label("dk2-recomp Folder:");
                    ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                        if ui.add_enabled(!busy, egui::Button::new("Browse...")).clicked() {
                            if let Some(dir) = rfd::FileDialog::new()
                                .set_title("Select dk2-recomp Folder")
                                .pick_folder()
                            {
                                self.cfg.repo_dir = dir.to_string_lossy().into_owned();
                                self.cfg.save();
                                self.refresh_status();
                            }
                        }
                        let w = ui.available_width().max(120.0);
                        let r2 = ui.add_sized(
                            [w, 24.0],
                            egui::TextEdit::singleline(&mut self.cfg.repo_dir)
                                .hint_text("Folder containing CMakeLists.txt and runtime/"),
                        );
                        if r2.changed() {
                            self.cfg.save();
                            self.refresh_status();
                        }
                    });
                });
            }
        });

        ui.add_space(8.0);

        full_width_group(ui, |ui| {
            ui.label(
                egui::RichText::new("2. Status Checklist")
                    .strong()
                    .color(egui::Color32::from_rgb(242, 178, 68)),
            );
            ui.add_space(4.0);

            if !self.status.repo_ok {
                status_row(
                    ui,
                    false,
                    "dk2-recomp runtime files",
                    "Not found next to launcher — select folder containing CMakeLists.txt & runtime/",
                );
            }
            status_row(
                ui,
                self.status.exe_path.is_some(),
                "DKII.EXE",
                self.status
                    .exe_path
                    .as_deref()
                    .unwrap_or("Not found in selected Game Folder"),
            );
            status_row(
                ui,
                self.status.data_ok,
                "Game Data/ folder",
                if self.status.data_ok {
                    "Found"
                } else {
                    "Missing Data/ directory in Game Folder"
                },
            );
            status_row(
                ui,
                self.status.lifted_ok,
                "Lifted C11 sources (generated/)",
                if self.status.lifted_ok {
                    "Ready"
                } else {
                    "Not lifted yet — click 'Build Everything'"
                },
            );
            status_row(
                ui,
                self.status.binary_ok,
                "Native binary (build/dk2_recomp)",
                if self.status.binary_ok {
                    "Built & ready to play"
                } else {
                    "Not compiled yet — click 'Build Everything'"
                },
            );

            ui.add_space(4.0);
            egui::CollapsingHeader::new(if self.status.all_deps_ok() {
                "System Build Dependencies (All OK)"
            } else {
                "System Build Dependencies (Some Missing!)"
            })
            .default_open(!self.status.all_deps_ok())
            .show(ui, |ui| {
                for dep in &self.status.deps {
                    status_row(ui, dep.ok, dep.name, &dep.detail);
                }
            });
        });

        ui.add_space(10.0);

        /* Primary Action Bar */
        full_width_group(ui, |ui| {
            ui.label(
                egui::RichText::new("3. Build & Launch")
                    .strong()
                    .color(egui::Color32::from_rgb(242, 178, 68)),
            );
            ui.add_space(6.0);

            ui.horizontal(|ui| {
                let can_build =
                    !busy && self.status.repo_ok && self.status.exe_path.is_some() && self.status.all_deps_ok();
                let can_play = !busy && self.status.binary_ok && self.status.data_ok;

                if ui
                    .add_enabled(
                        can_play,
                        egui::Button::new(
                            egui::RichText::new("▶  PLAY DUNGEON KEEPER 2")
                                .size(16.0)
                                .strong()
                                .color(egui::Color32::WHITE),
                        )
                        .min_size(egui::vec2(250.0, 42.0))
                        .fill(egui::Color32::from_rgb(148, 38, 24)),
                    )
                    .clicked()
                {
                    self.launch_game();
                }

                ui.add_space(8.0);

                if ui
                    .add_enabled(
                        can_build,
                        egui::Button::new(
                            egui::RichText::new("🔨 Build Everything")
                                .size(14.0)
                                .strong(),
                        )
                        .min_size(egui::vec2(170.0, 42.0)),
                    )
                    .on_hover_text("Lifts DKII.EXE (if needed), configures CMake, and compiles build/dk2_recomp")
                    .clicked()
                {
                    self.start_build_all(false);
                }

                ui.add_space(4.0);

                ui.vertical(|ui| {
                    if ui
                        .add_enabled(can_build, egui::Button::new("Re-lift DKII.EXE"))
                        .clicked()
                    {
                        self.start_lift_only();
                    }
                    if ui
                        .add_enabled(
                            !busy && self.status.repo_ok && self.status.lifted_ok,
                            egui::Button::new("Rebuild C/Vulkan Binary"),
                        )
                        .clicked()
                    {
                        self.start_compile_only();
                    }
                });
            });

            ui.add_space(6.0);
            ui.horizontal(|ui| {
                let mut changed = false;
                ui.label("Quick toggles:");
                changed |= ui.radio_value(&mut self.cfg.renderer, Renderer::Vulkan, "Vulkan").changed();
                changed |= ui.radio_value(&mut self.cfg.renderer, Renderer::OpenGL, "OpenGL").changed();
                ui.separator();
                changed |= ui.checkbox(&mut self.cfg.enhancements_enabled, "Enhancements (F9)").changed();
                if self.cfg.renderer == Renderer::Vulkan {
                    ui.add_enabled_ui(self.cfg.enhancements_enabled, |ui| {
                        changed |= ui.checkbox(&mut self.cfg.ray_tracing, "Ray Tracing").changed();
                        changed |= ui.checkbox(&mut self.cfg.path_tracing, "Full Path Tracing").changed();
                    });
                }
                if changed {
                    self.cfg.save();
                }
            });

            ui.add_space(4.0);
            ui.horizontal(|ui| {
                let mut changed = false;
                ui.label("Resolution:");
                changed |= resolution_combo(
                    ui,
                    "play_res_combo",
                    &mut self.cfg.res_width,
                    &mut self.cfg.res_height,
                    210.0,
                );
                ui.separator();
                changed |= ui
                    .checkbox(&mut self.cfg.fullscreen, "Borderless Fullscreen")
                    .changed();
                if changed {
                    self.cfg.save();
                }
            });
        });
    }

    fn ui_options_tab(&mut self, ui: &mut egui::Ui) {
        let mut changed = false;

        egui::ScrollArea::vertical()
            .auto_shrink([false, false])
            .show(ui, |ui| {
                full_width_group(ui, |ui| {
                    ui.label(
                        egui::RichText::new("Display & Startup")
                            .strong()
                            .color(egui::Color32::from_rgb(242, 178, 68)),
                    );
                    ui.horizontal(|ui| {
                        ui.label("Renderer:");
                        changed |= ui
                            .radio_value(&mut self.cfg.renderer, Renderer::Vulkan, "Vulkan (Recommended)")
                            .changed();
                        changed |= ui
                            .radio_value(&mut self.cfg.renderer, Renderer::OpenGL, "OpenGL")
                            .changed();
                    });
                    ui.horizontal(|ui| {
                        ui.label("Resolution:");
                        changed |= resolution_combo(
                            ui,
                            "options_res_combo",
                            &mut self.cfg.res_width,
                            &mut self.cfg.res_height,
                            220.0,
                        );
                        ui.add_space(6.0);
                        ui.label("Custom:");
                        changed |= ui
                            .add(
                                egui::DragValue::new(&mut self.cfg.res_width)
                                    .range(640..=3840)
                                    .speed(8),
                            )
                            .changed();
                        ui.label("×");
                        changed |= ui
                            .add(
                                egui::DragValue::new(&mut self.cfg.res_height)
                                    .range(480..=2160)
                                    .speed(8),
                            )
                            .changed();
                    });
                    changed |= ui
                        .checkbox(&mut self.cfg.fullscreen, "Borderless Fullscreen (F11 toggles live)")
                        .changed();
                    changed |= ui
                        .checkbox(&mut self.cfg.skip_movies, "Skip Intro & Briefing Movies (-nomovies)")
                        .changed();
                    changed |= ui
                        .checkbox(&mut self.cfg.force_2d_menu, "Force 2D Static Main Menu (DK2_FE2D)")
                        .changed();
                    changed |= ui
                        .checkbox(&mut self.cfg.show_fps_hud, "Show Compact FPS HUD")
                        .changed();
                    changed |= ui
                        .checkbox(&mut self.cfg.no_audio, "Disable Audio (DK2_NO_AUDIO)")
                        .changed();
                    ui.horizontal(|ui| {
                        ui.label("FPS Limit (0 = unlimited):");
                        changed |= ui
                            .add(egui::Slider::new(&mut self.cfg.fps_limit, 0..=240).suffix(" FPS"))
                            .changed();
                    });
                });

                ui.add_space(8.0);

                full_width_group(ui, |ui| {
                    ui.label(
                        egui::RichText::new("Graphics, PBR & Path Tracing")
                            .strong()
                            .color(egui::Color32::from_rgb(242, 178, 68)),
                    );
                    changed |= ui
                        .checkbox(
                            &mut self.cfg.enhancements_enabled,
                            "Enable All Graphical Enhancements (F9 live toggle)",
                        )
                        .changed();

                    ui.add_enabled_ui(self.cfg.enhancements_enabled, |ui| {
                        ui.horizontal(|ui| {
                            ui.label("MSAA:");
                            for m in [1u32, 2, 4, 8] {
                                changed |= ui
                                    .radio_value(&mut self.cfg.msaa, m, format!("{m}×"))
                                    .changed();
                            }
                        });
                        ui.horizontal(|ui| {
                            ui.label("Anisotropic Filtering:");
                            changed |= ui
                                .add(egui::Slider::new(&mut self.cfg.aniso, 1..=16).suffix("×"))
                                .changed();
                        });
                        if self.cfg.renderer == Renderer::Vulkan {
                            changed |= ui
                                .checkbox(&mut self.cfg.ssao, "Ambient Occlusion (SSAO)")
                                .changed();
                            changed |= ui
                                .checkbox(&mut self.cfg.bloom, "HDR Bloom (Torches / Lava / Spells)")
                                .changed();
                            changed |= ui
                                .checkbox(
                                    &mut self.cfg.ray_tracing,
                                    "Hardware Ray Tracing (BVH + Ray Query)",
                                )
                                .changed();
                            ui.add_enabled_ui(self.cfg.ray_tracing, |ui| {
                                ui.indent("pt_ind", |ui| {
                                    changed |= ui
                                        .checkbox(
                                            &mut self.cfg.path_tracing,
                                            "Full Path Tracing Mode (Multi-Bounce + Soft Shadows + SVGF)",
                                        )
                                        .changed();
                                });
                            });
                        } else {
                            ui.label(
                                egui::RichText::new(
                                    "Switch Renderer to Vulkan to configure SSAO, Bloom & Path Tracing.",
                                )
                                .weak(),
                            );
                        }
                    });
                });

                ui.add_space(8.0);

                full_width_group(ui, |ui| {
                    ui.label(
                        egui::RichText::new("HD Textures & Build Settings")
                            .strong()
                            .color(egui::Color32::from_rgb(242, 178, 68)),
                    );
                    changed |= ui
                        .checkbox(&mut self.cfg.replace_textures, "Enable HD Texture Replacements")
                        .changed();
                    changed |= ui
                        .checkbox(
                            &mut self.cfg.dump_textures,
                            "Dump 3D Textures to PNG (for upscaling)",
                        )
                        .changed();
                    ui.horizontal(|ui| {
                        ui.label("Custom Textures Dir (optional):");
                        let w = ui.available_width().max(140.0);
                        changed |= ui
                            .add_sized(
                                [w, 22.0],
                                egui::TextEdit::singleline(&mut self.cfg.custom_tex_dir)
                                    .hint_text("./textures (default)"),
                            )
                            .changed();
                    });
                    ui.separator();
                    ui.horizontal(|ui| {
                        ui.label("Compiler:");
                        changed |= ui
                            .radio_value(&mut self.cfg.use_clang, true, "Clang (recommended)")
                            .changed();
                        changed |= ui.radio_value(&mut self.cfg.use_clang, false, "GCC").changed();
                    });
                });
            });

        if changed {
            self.cfg.save();
        }
    }

    fn ui_console_tab(&mut self, ui: &mut egui::Ui) {
        ui.horizontal(|ui| {
            ui.checkbox(&mut self.auto_scroll, "Auto-scroll");
            if ui.button("Clear Log").clicked() {
                self.logs.clear();
            }
            if ui.button("Copy All").clicked() {
                ui.ctx().copy_text(self.logs.join("\n"));
            }
        });
        ui.add_space(4.0);

        egui::Frame::canvas(ui.style())
            .fill(egui::Color32::from_rgb(14, 12, 12))
            .show(ui, |ui| {
                ui.set_width(ui.available_width());
                egui::ScrollArea::vertical()
                    .stick_to_bottom(self.auto_scroll)
                    .auto_shrink([false, false])
                    .show(ui, |ui| {
                        for line in &self.logs {
                            let color = if line.starts_with("===") {
                                egui::Color32::from_rgb(242, 178, 68)
                            } else if line.contains("error:") || line.starts_with("[error]") {
                                egui::Color32::from_rgb(245, 105, 90)
                            } else if line.contains("warning:") {
                                egui::Color32::from_rgb(240, 200, 100)
                            } else {
                                egui::Color32::from_rgb(218, 212, 202)
                            };
                            ui.label(egui::RichText::new(line).monospace().size(12.0).color(color));
                        }
                    });
            });
    }
}

impl eframe::App for Dk2LauncherApp {
    fn update(&mut self, ctx: &egui::Context, _frame: &mut eframe::Frame) {
        let msgs = self.runner.poll();
        for m in msgs {
            match m {
                RunnerMsg::Log(line) => {
                    self.logs.push(line);
                    if self.logs.len() > 4000 {
                        self.logs.drain(0..500);
                    }
                }
                RunnerMsg::StepStarted(_) => {}
                RunnerMsg::Finished { ok, summary } => {
                    self.logs.push(format!("\n[done] {summary}"));
                    self.last_banner = Some((ok, summary));
                    self.refresh_status();
                }
            }
        }

        if self.runner.is_running() {
            ctx.request_repaint_after(std::time::Duration::from_millis(50));
        }

        egui::CentralPanel::default().show(ctx, |ui| {
            self.ui_header(ui);
            ui.add_space(4.0);
            match self.tab {
                Tab::Play => self.ui_play_tab(ui),
                Tab::Options => self.ui_options_tab(ui),
                Tab::Console => self.ui_console_tab(ui),
            }
        });
    }
}

fn full_width_group<R>(
    ui: &mut egui::Ui,
    add_contents: impl FnOnce(&mut egui::Ui) -> R,
) -> egui::InnerResponse<R> {
    egui::Frame::group(ui.style()).show(ui, |ui| {
        ui.set_width(ui.available_width());
        add_contents(ui)
    })
}

fn resolution_label(w: u32, h: u32) -> String {
    if let Some((_, _, label)) = RESOLUTION_PRESETS
        .iter()
        .find(|&&(pw, ph, _)| pw == w && ph == h)
    {
        (*label).to_string()
    } else {
        format!("{w}×{h} (Custom)")
    }
}

fn resolution_combo(
    ui: &mut egui::Ui,
    id_salt: &str,
    res_width: &mut u32,
    res_height: &mut u32,
    width: f32,
) -> bool {
    let mut changed = false;
    let selected = resolution_label(*res_width, *res_height);
    egui::ComboBox::from_id_salt(id_salt)
        .width(width)
        .selected_text(selected)
        .show_ui(ui, |ui| {
            for &(pw, ph, label) in RESOLUTION_PRESETS {
                let is_sel = *res_width == pw && *res_height == ph;
                if ui.selectable_label(is_sel, label).clicked() {
                    *res_width = pw;
                    *res_height = ph;
                    changed = true;
                }
            }
        });
    changed
}

fn status_row(ui: &mut egui::Ui, ok: bool, label: &str, detail: &str) {
    ui.horizontal(|ui| {
        let (icon, color) = if ok {
            ("✔", egui::Color32::from_rgb(115, 220, 125))
        } else {
            ("✖", egui::Color32::from_rgb(235, 105, 90))
        };
        ui.label(egui::RichText::new(icon).strong().color(color));
        ui.label(egui::RichText::new(label).strong());
        ui.label(egui::RichText::new("—").weak());
        ui.label(egui::RichText::new(detail).color(if ok {
            egui::Color32::from_rgb(190, 185, 175)
        } else {
            color
        }));
    });
}

fn apply_dk2_style(ctx: &egui::Context) {
    ctx.options_mut(|o| o.theme_preference = egui::ThemePreference::Dark);
    ctx.set_theme(egui::Theme::Dark);
    let mut visuals = egui::Visuals::dark();
    visuals.window_fill = egui::Color32::from_rgb(20, 17, 17);
    visuals.panel_fill = egui::Color32::from_rgb(22, 18, 18);
    visuals.extreme_bg_color = egui::Color32::from_rgb(14, 12, 12);
    visuals.widgets.inactive.bg_fill = egui::Color32::from_rgb(44, 32, 30);
    visuals.widgets.hovered.bg_fill = egui::Color32::from_rgb(86, 36, 28);
    visuals.widgets.active.bg_fill = egui::Color32::from_rgb(128, 42, 28);
    visuals.selection.bg_fill = egui::Color32::from_rgb(140, 44, 28);
    visuals.selection.stroke = egui::Stroke::new(1.0_f32, egui::Color32::from_rgb(242, 178, 68));
    ctx.set_visuals_of(egui::Theme::Dark, visuals);
}

#[cfg(target_os = "windows")]
fn prepend_msys2_path() {
    let candidates = [
        r"C:\msys64\clang64\bin",
        r"C:\msys64\usr\bin",
        r"D:\msys64\clang64\bin",
        r"D:\msys64\usr\bin",
    ];
    let current = std::env::var_os("PATH").unwrap_or_default();
    let existing: Vec<PathBuf> = std::env::split_paths(&current).collect();
    let mut new_paths: Vec<PathBuf> = Vec::new();
    for dir in candidates {
        let p = PathBuf::from(dir);
        if p.is_dir() && !existing.iter().any(|e| e.as_os_str().eq_ignore_ascii_case(p.as_os_str())) {
            new_paths.push(p);
        }
    }
    if !new_paths.is_empty() {
        new_paths.extend(existing);
        if let Ok(joined) = std::env::join_paths(new_paths) {
            // SAFETY: Called at the very start of main() before spawning any threads.
            unsafe { std::env::set_var("PATH", joined) };
        }
    }
}

fn main() -> eframe::Result<()> {
    #[cfg(target_os = "windows")]
    prepend_msys2_path();

    if let Some(code) = cli::maybe_run_cli() {
        std::process::exit(code);
    }

    let opts = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_title("Dungeon Keeper 2 — Recomp Launcher")
            .with_inner_size([780.0, 620.0])
            .with_min_inner_size([660.0, 500.0]),
        ..Default::default()
    };
    eframe::run_native(
        "dk2-launcher",
        opts,
        Box::new(|cc| Ok(Box::new(Dk2LauncherApp::new(cc)))),
    )
}
