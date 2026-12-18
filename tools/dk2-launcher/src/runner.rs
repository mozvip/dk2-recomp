use std::io::{BufRead, BufReader};
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Receiver, Sender};
use std::sync::{Arc, Mutex};
use std::thread;

#[derive(Debug, Clone)]
pub struct StepCmd {
    pub label: String,
    pub program: String,
    pub args: Vec<String>,
    pub cwd: PathBuf,
    pub env: Vec<(String, String)>,
}

#[derive(Debug, Clone)]
pub enum RunnerMsg {
    Log(String),
    StepStarted(String),
    Finished { ok: bool, summary: String },
}

pub struct TaskRunner {
    rx: Option<Receiver<RunnerMsg>>,
    running: Arc<AtomicBool>,
    cancel_flag: Arc<AtomicBool>,
    active_child: Arc<Mutex<Option<Child>>>,
    pub current_label: String,
}

impl Default for TaskRunner {
    fn default() -> Self {
        Self {
            rx: None,
            running: Arc::new(AtomicBool::new(false)),
            cancel_flag: Arc::new(AtomicBool::new(false)),
            active_child: Arc::new(Mutex::new(None)),
            current_label: String::new(),
        }
    }
}

impl TaskRunner {
    pub fn is_running(&self) -> bool {
        self.running.load(Ordering::SeqCst)
    }

    pub fn start_pipeline(&mut self, steps: Vec<StepCmd>) {
        if self.is_running() || steps.is_empty() {
            return;
        }
        let (tx, rx) = mpsc::channel();
        self.rx = Some(rx);
        self.running.store(true, Ordering::SeqCst);
        self.cancel_flag.store(false, Ordering::SeqCst);
        self.current_label = steps[0].label.clone();

        let running = Arc::clone(&self.running);
        let cancel_flag = Arc::clone(&self.cancel_flag);
        let active_child = Arc::clone(&self.active_child);

        thread::spawn(move || {
            let mut all_ok = true;
            let mut last_err = String::new();

            for step in steps {
                if cancel_flag.load(Ordering::SeqCst) {
                    all_ok = false;
                    last_err = "Cancelled by user".into();
                    break;
                }

                let _ = tx.send(RunnerMsg::StepStarted(step.label.clone()));
                let _ = tx.send(RunnerMsg::Log(format!(
                    "\n=== {} ===\n$ {} {}\n",
                    step.label,
                    step.program,
                    step.args.join(" ")
                )));

                match run_one_step(&step, &tx, &active_child) {
                    Ok(true) => {}
                    Ok(false) => {
                        all_ok = false;
                        last_err = format!("{} failed", step.label);
                        break;
                    }
                    Err(e) => {
                        all_ok = false;
                        last_err = format!("Failed to start '{}': {}", step.program, e);
                        let _ = tx.send(RunnerMsg::Log(format!("[error] {last_err}")));
                        break;
                    }
                }
            }

            if let Ok(mut guard) = active_child.lock() {
                *guard = None;
            }
            running.store(false, Ordering::SeqCst);

            let summary = if all_ok {
                "Completed successfully.".to_string()
            } else {
                last_err
            };
            let _ = tx.send(RunnerMsg::Finished {
                ok: all_ok,
                summary,
            });
        });
    }

    pub fn stop(&self) {
        self.cancel_flag.store(true, Ordering::SeqCst);
        if let Ok(mut guard) = self.active_child.lock() {
            if let Some(child) = guard.as_mut() {
                let _ = child.kill();
            }
        }
    }

    pub fn poll(&mut self) -> Vec<RunnerMsg> {
        let mut out = Vec::new();
        if let Some(rx) = &self.rx {
            while let Ok(msg) = rx.try_recv() {
                if let RunnerMsg::StepStarted(ref lbl) = msg {
                    self.current_label = lbl.clone();
                } else if matches!(msg, RunnerMsg::Finished { .. }) {
                    self.current_label.clear();
                }
                out.push(msg);
            }
        }
        out
    }
}

fn run_one_step(
    step: &StepCmd,
    tx: &Sender<RunnerMsg>,
    active_child: &Arc<Mutex<Option<Child>>>,
) -> std::io::Result<bool> {
    let mut cmd = Command::new(&step.program);
    cmd.args(&step.args)
        .current_dir(&step.cwd)
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    for (k, v) in &step.env {
        cmd.env(k, v);
    }

    let mut child = cmd.spawn()?;
    let stdout = child.stdout.take();
    let stderr = child.stderr.take();

    if let Ok(mut guard) = active_child.lock() {
        *guard = Some(child);
    }

    let tx_out = tx.clone();
    let h_out = thread::spawn(move || {
        if let Some(out) = stdout {
            let reader = BufReader::new(out);
            for line in reader.lines().map_while(Result::ok) {
                let _ = tx_out.send(RunnerMsg::Log(line));
            }
        }
    });

    let tx_err = tx.clone();
    let h_err = thread::spawn(move || {
        if let Some(err) = stderr {
            let reader = BufReader::new(err);
            for line in reader.lines().map_while(Result::ok) {
                let _ = tx_err.send(RunnerMsg::Log(line));
            }
        }
    });

    let _ = h_out.join();
    let _ = h_err.join();

    let status = if let Ok(mut guard) = active_child.lock() {
        if let Some(mut c) = guard.take() {
            c.wait()?
        } else {
            return Ok(false);
        }
    } else {
        return Ok(false);
    };

    Ok(status.success())
}
