// DGBMiner GPU app (dgbminer-gpu-gui.exe): runs dgbminer-gpu.exe as a child process and shows its
// dashboard. The miner does all the work; this side only
//   - keeps the settings (settings.json in the app's config folder),
//   - starts/stops the miner with those settings and restarts it if it
//     exits (5 s, 10 s ... 60 s backoff; a run over 2 minutes resets it),
//   - keeps the last few thousand log lines for the Log panel,
//   - forwards the page's /1/* API calls to 127.0.0.1:<port>, adding a
//     per-session token so pause/resume/pool switching work.
// A miner crash or GPU driver reset can't take the window down, and on
// Windows a job object kills the miner if the GUI itself dies.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use serde::{Deserialize, Serialize};
use std::collections::VecDeque;
use std::io::{Read, Write};
use std::net::{Ipv4Addr, SocketAddr, TcpListener, TcpStream};
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant};
use tauri::{Manager, State};

const ALGOS: [&str; 5] = ["odo", "qubit", "skein", "scrypt", "sha256d"];
const MINER_EXE: &str = "dgbminer-gpu.exe";
// Default pool per algo: DigiHash (digihash.digibyte.io), the lowest
// starting-difficulty port, as in the miner. Fee 10%, odo 9.5%.
const DEFAULT_POOLS: [(&str, &str); 5] = [
    ("odo", "digihash.digibyte.io:3037"),
    ("qubit", "digihash.digibyte.io:3036"),
    ("skein", "digihash.digibyte.io:3259"),
    ("scrypt", "digihash.digibyte.io:3009"),
    ("sha256d", "digihash.digibyte.io:3008"),
];

fn default_pool(algo: &str) -> &'static str {
    DEFAULT_POOLS.iter().find(|(a, _)| *a == algo).map_or("", |(_, p)| *p)
}

// An empty pool field means the default pool for the chosen algo. Each
// DigiHash port serves one algorithm, so a DigiHash pool (any port, with or
// without a stratum+ scheme) is moved to the chosen algo's port; any other
// pool is left exactly as typed.
fn fill_default_pool(s: &mut Settings) {
    // most pools ignore the password; "x" is what they expect when it is unused
    if s.password.trim().is_empty() {
        s.password = "x".into();
    }
    let def = default_pool(&s.algo);
    if s.pools.trim().is_empty() {
        s.pools = def.to_string();
        return;
    }
    if def.is_empty() {
        return;
    }
    s.pools = s
        .pools
        .split(',')
        .map(|p| {
            let p = p.trim();
            let (scheme, rest) = p.find("://").map_or(("", p), |i| p.split_at(i + 3));
            let host = rest.split([':', '/']).next().unwrap_or("");
            if host.eq_ignore_ascii_case("digihash.digibyte.io") {
                format!("{scheme}{def}")
            } else {
                p.to_string()
            }
        })
        .collect::<Vec<_>>()
        .join(",");
}
const LOG_CAP: usize = 4000;
const BACKOFF_MIN: u64 = 5;
const BACKOFF_MAX: u64 = 60;
const STABLE_RUN: Duration = Duration::from_secs(120);

#[derive(Clone, PartialEq, Serialize, Deserialize)]
#[serde(default)]
struct Settings {
    algo: String,
    address: String,
    pools: String,
    password: String,
    devices: String,
    intensity: String,
    power_limit: u32, // % of each GPU's default power limit; 0 = leave it as it is
    // Shorter batches on the GPU that drives the monitor (the miner's
    // default); off = DGB_DISPLAY_BATCH_MS=60, the same as the other GPUs.
    smooth_desktop: bool,
    api_port: u16,
    extra_args: String,
    miner_path: String,
    autostart: bool,
    restart: bool,
    // The one-time driver note for GTX 900/10 / Titan V cards was dismissed.
    driver_note_seen: bool,
}

impl Default for Settings {
    fn default() -> Self {
        Settings {
            algo: "odo".into(),
            address: String::new(),
            pools: default_pool("odo").into(),
            password: "x".into(),
            devices: String::new(),
            intensity: String::new(),
            power_limit: 0,
            smooth_desktop: true,
            api_port: 4048,
            extra_args: String::new(),
            miner_path: String::new(),
            autostart: false,
            restart: true,
            driver_note_seen: false,
        }
    }
}

struct Inner {
    settings: Settings,
    want: bool,
    child: Option<Child>,
    port: u16,
    started: Option<Instant>,
    backoff: u64,
    retry_at: Option<Instant>,
    restarts: u32,
    last_exit: Option<String>,
    error: Option<String>,
    log: VecDeque<String>,
    seq: u64, // number of lines ever logged; log holds the last LOG_CAP
    // A miner this app did not start (e.g. from a command prompt) that
    // answers on its status API: (port, pid). Shown read-only; Stop ends it.
    attached: Option<(u16, u32)>,
}

struct App {
    inner: Mutex<Inner>,
    // Held while a miner is being stopped or started, so a stop (which can
    // take seconds) runs without `inner` locked: the window, the log reader
    // and the supervisor keep going meanwhile. Take it before `inner`.
    ops: Mutex<()>,
    token: String,
    // Running as administrator: needed for the power limit.
    elevated: bool,
    // `miner --list-gpus`, run once: cards, driver, power ranges.
    gpus: Mutex<Option<serde_json::Value>>,
    settings_path: PathBuf,
    job: job::Job,
}

impl App {
    fn lock(&self) -> MutexGuard<'_, Inner> {
        self.inner.lock().unwrap_or_else(|e| e.into_inner())
    }
    fn ops(&self) -> MutexGuard<'_, ()> {
        self.ops.lock().unwrap_or_else(|e| e.into_inner())
    }
}

fn push_log(g: &mut Inner, line: String) {
    if g.log.len() >= LOG_CAP {
        g.log.pop_front();
    }
    g.log.push_back(line);
    g.seq += 1;
}

fn gui_log(g: &mut Inner, msg: &str) {
    push_log(g, format!("[gui] {msg}"));
}

// ---------------------------------------------------------------- settings

fn load_settings(path: &Path) -> Settings {
    let mut s: Settings = std::fs::read_to_string(path)
        .ok()
        .and_then(|s| serde_json::from_str(&s).ok())
        .unwrap_or_default();
    fill_default_pool(&mut s);
    s
}

fn store_settings(path: &Path, s: &Settings) -> Result<(), String> {
    if let Some(dir) = path.parent() {
        std::fs::create_dir_all(dir).map_err(|e| format!("can't create {}: {e}", dir.display()))?;
    }
    let tmp = path.with_extension("json.tmp");
    let text = serde_json::to_string_pretty(s).map_err(|e| e.to_string())?;
    std::fs::write(&tmp, text).map_err(|e| format!("can't write {}: {e}", tmp.display()))?;
    std::fs::rename(&tmp, path).map_err(|e| format!("can't save {}: {e}", path.display()))
}

fn bad_text(s: &str) -> bool {
    s.chars().any(|c| c.is_whitespace() || c.is_control())
}

// Everything the miner needs before it is worth starting. The miner checks
// the details itself (and says so in the log); this catches what would
// otherwise be a restart loop on an empty form.
fn validate(s: &Settings) -> Result<(), String> {
    if !ALGOS.contains(&s.algo.as_str()) {
        return Err(format!("unknown algorithm '{}'", s.algo));
    }
    if s.address.is_empty() {
        return Err("enter your wallet address (optionally ADDRESS.rigname)".into());
    }
    if bad_text(&s.address) {
        return Err("the wallet address can't contain spaces".into());
    }
    if s.pools.is_empty() {
        return Err("enter a pool (host:port, or several separated by commas)".into());
    }
    if bad_text(&s.pools) {
        return Err("pools can't contain spaces; separate backups with commas".into());
    }
    if s.password.chars().any(|c| c.is_control()) {
        return Err("the password can't contain control characters".into());
    }
    if !s.devices.chars().all(|c| c.is_ascii_digit() || c == ',') {
        return Err("GPUs: list device numbers like 0,2 or leave empty for all".into());
    }
    let i = s.intensity.trim();
    if !(i.is_empty() || i == "auto" || i.chars().all(|c| c.is_ascii_digit() || c == ',')) {
        return Err("intensity: leave empty (auto) or give N or N,N,...".into());
    }
    if s.power_limit != 0 && !(50..=100).contains(&s.power_limit) {
        return Err("power limit: 50-100 (% of the card's default), or Off".into());
    }
    if s.api_port < 1024 {
        return Err("API port must be 1024-65535".into());
    }
    if s.extra_args.chars().any(|c| c.is_control()) {
        return Err("extra arguments can't contain control characters".into());
    }
    Ok(())
}

const LOG_FILE_MAX: u64 = 50 * 1024 * 1024;

// The miner's full log on disk (the Log panel only keeps the last LOG_CAP
// lines): miner.log next to settings.json; over LOG_FILE_MAX it becomes
// miner.old.log at the next start.
fn miner_log_path(settings_path: &Path) -> PathBuf {
    let p = settings_path.with_file_name("miner.log");
    if std::fs::metadata(&p).map(|m| m.len() > LOG_FILE_MAX).unwrap_or(false) {
        let _ = std::fs::rename(&p, settings_path.with_file_name("miner.old.log"));
    }
    p
}

fn build_args(s: &Settings, token: &str) -> Vec<String> {
    let mut a: Vec<String> = vec![s.algo.clone(), s.address.clone(), s.pools.clone()];
    if !s.password.is_empty() {
        a.extend(["-p".into(), s.password.clone()]);
    }
    if !s.devices.is_empty() {
        a.extend(["-d".into(), s.devices.clone()]);
    }
    let i = s.intensity.trim();
    if !i.is_empty() && i != "auto" {
        a.extend(["-i".into(), i.to_string()]);
    }
    if s.power_limit > 0 {
        a.extend(["--power-limit".into(), s.power_limit.to_string()]);
    }
    a.extend(["-b".into(), format!("127.0.0.1:{}", s.api_port)]);
    a.extend(["--api-token".into(), token.to_string()]);
    a.extend(s.extra_args.split_whitespace().map(String::from));
    a
}

// The command line as shown in the log: no token, no password.
fn shown_args(args: &[String]) -> String {
    let mut out = Vec::with_capacity(args.len());
    let mut hide = false;
    for a in args {
        out.push(if hide { "***".to_string() } else { a.clone() });
        hide = a == "--api-token" || a == "-p";
    }
    out.join(" ")
}

// The miner sits next to the GUI in a release; in a dev tree the GUI is in
// gui/target/<profile>/ and the miner in build/.
// Running as administrator, only the miner next to the app (or in the build
// folder) is started: settings.json can be changed by any program the user
// runs, and a "miner path" there must not get it administrator rights.
fn find_miner(s: &Settings) -> Result<PathBuf, String> {
    if !s.miner_path.trim().is_empty() && !*ELEVATED {
        let p = PathBuf::from(s.miner_path.trim());
        return if p.is_file() { Ok(p) } else { Err(format!("miner not found at {}", p.display())) };
    }
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    let mut dir = exe.parent().map(Path::to_path_buf);
    for depth in 0..5 {
        let Some(d) = dir else { break };
        let candidates = if depth == 0 {
            vec![d.join(MINER_EXE)]
        } else {
            vec![d.join(MINER_EXE), d.join("build").join(MINER_EXE)]
        };
        if let Some(p) = candidates.into_iter().find(|p| p.is_file()) {
            return Ok(p);
        }
        dir = d.parent().map(Path::to_path_buf);
    }
    Err(format!("{MINER_EXE} not found next to the GUI; set its path in Settings"))
}

// ------------------------------------------------------------ child process

fn strip_ansi(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    let mut it = s.chars().peekable();
    while let Some(c) = it.next() {
        if c == '\x1b' {
            if it.peek() == Some(&'[') {
                it.next();
                while let Some(&n) = it.peek() {
                    it.next();
                    if ('@'..='~').contains(&n) {
                        break;
                    }
                }
            }
            continue;
        }
        if c != '\r' {
            out.push(c);
        }
    }
    out
}

fn pipe_reader<R: Read + Send + 'static>(app: Arc<App>, mut r: R) {
    std::thread::spawn(move || {
        let mut buf = [0u8; 4096];
        let mut pending: Vec<u8> = Vec::new();
        loop {
            let n = match r.read(&mut buf) {
                Ok(0) | Err(_) => break,
                Ok(n) => n,
            };
            pending.extend_from_slice(&buf[..n]);
            let mut lines = Vec::new();
            while let Some(pos) = pending.iter().position(|&b| b == b'\n') {
                let line: Vec<u8> = pending.drain(..=pos).collect();
                lines.push(strip_ansi(&String::from_utf8_lossy(&line[..line.len() - 1])));
            }
            if pending.len() > 16384 {
                lines.push(strip_ansi(&String::from_utf8_lossy(&pending)));
                pending.clear();
            }
            if !lines.is_empty() {
                let mut g = app.lock();
                for l in lines.into_iter().filter(|l| !l.trim().is_empty()) {
                    push_log(&mut g, l);
                }
            }
        }
        if !pending.is_empty() {
            let l = strip_ansi(&String::from_utf8_lossy(&pending));
            push_log(&mut app.lock(), l);
        }
    });
}

fn port_free(port: u16) -> bool {
    TcpListener::bind(SocketAddr::from((Ipv4Addr::LOCALHOST, port))).is_ok()
}

fn spawn(app: &Arc<App>, g: &mut Inner) -> Result<(), String> {
    let s = g.settings.clone();
    validate(&s)?;
    let exe = find_miner(&s)?;
    if !port_free(s.api_port) {
        return Err(format!(
            "API port {} is in use (is another miner running?); pick another port in Settings",
            s.api_port
        ));
    }
    let mut args = build_args(&s, &app.token);
    if !s.extra_args.contains("--log-file") {
        let lp = miner_log_path(&app.settings_path);
        if let Some(dir) = lp.parent() {
            let _ = std::fs::create_dir_all(dir);
        }
        args.extend(["--log-file".into(), lp.display().to_string()]);
    }
    let mut cmd = Command::new(&exe);
    cmd.args(&args).stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::piped());
    if let Some(dir) = exe.parent() {
        cmd.current_dir(dir);
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    if !s.smooth_desktop {
        cmd.env("DGB_DISPLAY_BATCH_MS", "60");
    }
    let mut child = cmd.spawn().map_err(|e| format!("can't start {}: {e}", exe.display()))?;
    app.job.add(&child);
    if let Some(o) = child.stdout.take() {
        pipe_reader(app.clone(), o);
    }
    if let Some(e) = child.stderr.take() {
        pipe_reader(app.clone(), e);
    }
    gui_log(g, &format!("started {} {} (pid {})", exe.display(), shown_args(&args), child.id()));
    g.child = Some(child);
    g.port = s.api_port;
    g.started = Some(Instant::now());
    g.error = None;
    Ok(())
}

// Ask the miner to quit through its API first, so it ends the way Ctrl+C
// does and puts back the GPUs' power limits; kill it if it does not answer
// or has not ended within 5 s. `inner` is unlocked while waiting (the caller
// holds app.ops()); the guard returned is a fresh lock.
fn stop_miner<'a>(app: &'a App, mut g: MutexGuard<'a, Inner>) -> MutexGuard<'a, Inner> {
    g.started = None;
    g.retry_at = None;
    let Some(mut c) = g.child.take() else { return g };
    let port = g.port;
    drop(g);
    let asked = matches!(
        http(port, "POST", "/1/quit", "", Some(&app.token), Duration::from_millis(1500)),
        Ok((200, _))
    );
    let mut ended = false;
    if asked {
        let until = Instant::now() + Duration::from_secs(5);
        while Instant::now() < until {
            if let Ok(Some(_)) = c.try_wait() {
                ended = true;
                break;
            }
            std::thread::sleep(Duration::from_millis(50));
        }
    }
    if !ended {
        let _ = c.kill();
    }
    let _ = c.wait();
    let mut g = app.lock();
    gui_log(&mut g, if ended { "miner stopped" } else { "miner did not quit in time: ended it" });
    g
}

// Watches the child: notices exits, schedules restarts with backoff.
fn supervisor(app: Arc<App>) {
    let mut tick: u32 = 0;
    std::thread::spawn(move || loop {
        std::thread::sleep(Duration::from_millis(500));
        tick = tick.wrapping_add(1);
        if tick % 4 == 0 {
            probe_outside_miner(&app);
        }
        let mut g = app.lock();
        let exited = match g.child.as_mut().map(|c| c.try_wait()) {
            Some(Ok(Some(st))) => Some(st),
            _ => None,
        };
        if let Some(st) = exited {
            g.child = None;
            let ran = g.started.take().map(|t| t.elapsed()).unwrap_or_default();
            let code = st.code().map_or("unknown".to_string(), |c| format!("{c}"));
            g.last_exit = Some(format!("exit code {code} after {}s", ran.as_secs()));
            if g.want && g.settings.restart {
                g.backoff = if ran >= STABLE_RUN || g.backoff == 0 {
                    BACKOFF_MIN
                } else {
                    (g.backoff * 2).min(BACKOFF_MAX)
                };
                g.retry_at = Some(Instant::now() + Duration::from_secs(g.backoff));
                let msg = format!("miner exited (code {code}); restarting in {} s", g.backoff);
                gui_log(&mut g, &msg);
            } else {
                g.want = false;
                gui_log(&mut g, &format!("miner exited (code {code})"));
            }
        }
        let due = g.retry_at.is_some_and(|t| Instant::now() >= t);
        if g.want && g.child.is_none() && due {
            // a stop or start is in progress: leave it to that, look again next tick
            let Ok(_ops) = app.ops.try_lock() else { continue };
            g.retry_at = None;
            match spawn(&app, &mut g) {
                Ok(()) => g.restarts += 1,
                Err(e) => {
                    gui_log(&mut g, &e);
                    g.error = Some(e);
                    g.want = false;
                }
            }
        }
    });
}

// ----------------------------------------------------------------- commands

#[derive(Serialize)]
struct Status {
    state: &'static str, // running | waiting | stopped
    pid: Option<u32>,
    uptime: u64,
    restarts: u32,
    retry_in: Option<u64>,
    last_exit: Option<String>,
    error: Option<String>,
    miner: Result<String, String>,
    log_seq: u64,
}

#[derive(Serialize)]
struct StateOut {
    settings: Settings,
    status: Status,
    algos: [&'static str; 5],
    default_pools: [(&'static str, &'static str); 5],
    settings_file: String,
    elevated: bool,
}

fn status(g: &Inner) -> Status {
    let now = Instant::now();
    Status {
        state: if g.child.is_some() {
            "running"
        } else if g.want {
            "waiting"
        } else if g.attached.is_some() {
            "attached"
        } else {
            "stopped"
        },
        pid: g.child.as_ref().map(Child::id).or(g.attached.map(|(_, pid)| pid)),
        uptime: g.started.map_or(0, |t| t.elapsed().as_secs()),
        restarts: g.restarts,
        retry_in: g.retry_at.map(|t| t.saturating_duration_since(now).as_secs()),
        last_exit: g.last_exit.clone(),
        error: g.error.clone(),
        miner: find_miner(&g.settings).map(|p| p.display().to_string()),
        log_seq: g.seq,
    }
}

// Every command runs off the window's thread ((async)), so a slow miner or a
// held lock can never freeze the window (resize, repaint).
#[tauri::command(async)]
fn get_state(app: State<'_, Arc<App>>) -> Result<StateOut, String> {
    let g = app.lock();
    Ok(StateOut {
        settings: g.settings.clone(),
        status: status(&g),
        algos: ALGOS,
        default_pools: DEFAULT_POOLS,
        settings_file: app.settings_path.display().to_string(),
        elevated: app.elevated,
    })
}

// The GPUs, the driver version and each card's power range, from
// `dgbminer-gpu --list-gpus` (run once, then cached): the Settings page
// lists the cards by name, shows watts for the power limit, and the driver
// note for GTX 900/10 / Titan V cards comes from it.
#[tauri::command(async)]
fn gpu_info(app: State<'_, Arc<App>>) -> Result<serde_json::Value, String> {
    if let Some(v) = app.gpus.lock().unwrap_or_else(|e| e.into_inner()).clone() {
        return Ok(v);
    }
    let exe = {
        let g = app.lock();
        find_miner(&g.settings)?
    };
    let mut cmd = Command::new(&exe);
    cmd.arg("--list-gpus").stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    let mut child = cmd.spawn().map_err(|e| format!("can't start {}: {e}", exe.display()))?;
    // read on a thread, so a full pipe can never stall the miner
    let reader = child.stdout.take().map(|mut o| {
        std::thread::spawn(move || {
            let mut out = String::new();
            let _ = o.read_to_string(&mut out);
            out
        })
    });
    let until = Instant::now() + Duration::from_secs(30);
    loop {
        match child.try_wait() {
            Ok(Some(_)) => break,
            Ok(None) if Instant::now() < until => std::thread::sleep(Duration::from_millis(100)),
            _ => {
                let _ = child.kill();
                let _ = child.wait();
                return Err("the miner did not list the GPUs within 30 s".into());
            }
        }
    }
    let out = reader.and_then(|t| t.join().ok()).unwrap_or_default();
    // Startup log lines come first; the JSON is the line starting {"driver"
    let line = out
        .lines()
        .rev()
        .find(|l| l.starts_with("{\"driver\""))
        .ok_or("this miner cannot list GPUs (update dgbminer-gpu.exe)")?;
    let v: serde_json::Value = serde_json::from_str(line).map_err(|e| e.to_string())?;
    *app.gpus.lock().unwrap_or_else(|e| e.into_inner()) = Some(v.clone());
    Ok(v)
}

// Windows lets only an administrator change a GPU's power limit.
#[cfg(windows)]
fn is_elevated() -> bool {
    use windows_sys::Win32::Foundation::{CloseHandle, HANDLE};
    use windows_sys::Win32::Security::{GetTokenInformation, TokenElevation, TOKEN_ELEVATION, TOKEN_QUERY};
    use windows_sys::Win32::System::Threading::{GetCurrentProcess, OpenProcessToken};
    unsafe {
        let mut tok: HANDLE = std::ptr::null_mut();
        if OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut tok) == 0 {
            return false;
        }
        let mut e = TOKEN_ELEVATION { TokenIsElevated: 0 };
        let mut n = 0u32;
        let ok = GetTokenInformation(
            tok,
            TokenElevation,
            &mut e as *mut TOKEN_ELEVATION as *mut core::ffi::c_void,
            std::mem::size_of::<TOKEN_ELEVATION>() as u32,
            &mut n,
        );
        CloseHandle(tok);
        ok != 0 && e.TokenIsElevated != 0
    }
}

#[cfg(not(windows))]
fn is_elevated() -> bool {
    false
}

// Start this app again as administrator (Windows asks first), then close
// this copy. A running miner is stopped first, so the two never share the
// GPUs, and the new copy starts mining again (--start). If the prompt is
// refused, the miner is started again here.
#[tauri::command(async)]
fn restart_as_admin(handle: tauri::AppHandle, app: State<'_, Arc<App>>) -> Result<(), String> {
    let exe = std::env::current_exe().map_err(|e| e.to_string())?;
    let _ops = app.ops();
    let was_mining = {
        let mut g = app.lock();
        let w = g.want;
        if w {
            gui_log(&mut g, "restarting the app as administrator");
            g.want = false;
            drop(stop_miner(&app, g));
        }
        w
    };
    // The new copy waits for this one to close (WebView2 will not share its
    // data folder across elevation levels) and uses this settings file even
    // if Windows asked for another account's password.
    let mut args = format!("--wait-pid {} --settings \"{}\"", std::process::id(), app.settings_path.display());
    if was_mining {
        args.push_str(" --start");
    }
    match run_as_admin(&exe, &args) {
        Ok(()) => {
            handle.exit(0);
            Ok(())
        }
        Err(e) => {
            if was_mining {
                let mut g = app.lock();
                g.backoff = 0;
                match spawn(&app, &mut g) {
                    Ok(()) => g.want = true,
                    Err(e2) => {
                        gui_log(&mut g, &e2);
                        g.error = Some(e2);
                    }
                }
            }
            Err(e)
        }
    }
}

#[cfg(windows)]
fn run_as_admin(exe: &Path, args: &str) -> Result<(), String> {
    use std::os::windows::ffi::OsStrExt;
    use windows_sys::Win32::UI::Shell::ShellExecuteW;
    use windows_sys::Win32::UI::WindowsAndMessaging::SW_SHOWNORMAL;
    let wide = |s: &std::ffi::OsStr| s.encode_wide().chain(Some(0)).collect::<Vec<u16>>();
    let verb = wide("runas".as_ref());
    let file = wide(exe.as_os_str());
    let params = wide(args.as_ref());
    let r = unsafe {
        ShellExecuteW(std::ptr::null_mut(), verb.as_ptr(), file.as_ptr(), params.as_ptr(),
                      std::ptr::null(), SW_SHOWNORMAL)
    };
    // > 32 is success; the user refusing the Windows prompt gives 5 (access denied)
    if r as isize > 32 {
        Ok(())
    } else {
        Err("Windows did not start the app as administrator (the prompt was refused)".into())
    }
}

#[cfg(not(windows))]
fn run_as_admin(_exe: &Path, _args: &str) -> Result<(), String> {
    Err("only on Windows".into())
}

// The settings the miner is started with (all but the app's own options).
fn same_run(a: &Settings, b: &Settings) -> bool {
    let mut b = b.clone();
    b.autostart = a.autostart;
    b.restart = a.restart;
    b.driver_note_seen = a.driver_note_seen;
    *a == b
}

// Saves the settings. If the miner is running (or waiting to restart) and a
// setting it was started with changed (algorithm, GPUs, pool, ...), it is
// restarted with the new ones: the miner reads them only at start. Returns
// "restarted", or "saved" when the running miner was left alone.
#[tauri::command(async)]
fn save_settings(app: State<'_, Arc<App>>, settings: Settings) -> Result<String, String> {
    let mut s = settings;
    for f in [&mut s.algo, &mut s.address, &mut s.pools, &mut s.devices, &mut s.intensity, &mut s.miner_path] {
        *f = f.trim().to_string();
    }
    s.pools = s.pools.split(',').map(str::trim).filter(|p| !p.is_empty()).collect::<Vec<_>>().join(",");
    fill_default_pool(&mut s);
    let a = app.inner().clone();
    let _ops = a.ops();
    let mut g = a.lock();
    let restart = g.want && !same_run(&g.settings, &s);
    if restart {
        // check before stopping, so a bad form leaves the miner running
        validate(&s)?;
        find_miner(&s)?;
    }
    store_settings(&a.settings_path, &s)?;
    g.settings = s;
    if !restart {
        return Ok("saved".into());
    }
    gui_log(&mut g, "settings changed: restarting the miner");
    g = stop_miner(&a, g);
    g.backoff = 0;
    g.restarts = 0;
    g.last_exit = None;
    match spawn(&a, &mut g) {
        Ok(()) => Ok("restarted".into()),
        Err(e) => {
            g.error = Some(e.clone());
            g.want = false;
            Err(e)
        }
    }
}

#[tauri::command(async)]
fn start(app: State<'_, Arc<App>>) -> Result<(), String> {
    let a = app.inner().clone();
    let _ops = a.ops();
    let mut g = a.lock();
    if g.child.is_some() {
        return Ok(());
    }
    if let Some((port, pid)) = g.attached {
        return Err(format!(
            "a miner started outside this app is already running (pid {pid}, status on port {port}); \
             stop it first"
        ));
    }
    g.retry_at = None;
    g.backoff = 0;
    g.restarts = 0;
    g.last_exit = None;
    match spawn(&a, &mut g) {
        Ok(()) => {
            g.want = true;
            Ok(())
        }
        Err(e) => {
            g.error = Some(e.clone());
            g.want = false;
            Err(e)
        }
    }
}

#[tauri::command(async)]
fn stop(app: State<'_, Arc<App>>) -> Result<(), String> {
    let _ops = app.ops();
    let mut g = app.lock();
    g.want = false;
    if g.child.is_none() {
        if let Some((_, pid)) = g.attached.take() {
            let msg = match end_process(pid) {
                Ok(()) => format!("stopped the miner started outside the app (pid {pid})"),
                Err(e) => format!("could not stop pid {pid}: {e}"),
            };
            gui_log(&mut g, &msg);
            return Ok(());
        }
    }
    drop(stop_miner(&app, g));
    Ok(())
}

#[derive(Serialize)]
struct LogOut {
    next: u64,
    lines: Vec<String>,
}

#[tauri::command(async)]
fn log_since(app: State<'_, Arc<App>>, seq: u64) -> Result<LogOut, String> {
    let g = app.lock();
    let first = g.seq - g.log.len() as u64;
    let from = seq.clamp(first, g.seq);
    Ok(LogOut { next: g.seq, lines: g.log.iter().skip((from - first) as usize).cloned().collect() })
}

// One HTTP/1.0 request to the miner's API on loopback.
fn http(port: u16, method: &str, path: &str, body: &str, token: Option<&str>, timeout: Duration)
    -> Result<(u16, String), String> {
    let addr = SocketAddr::from((Ipv4Addr::LOCALHOST, port));
    let mut s = TcpStream::connect_timeout(&addr, timeout.min(Duration::from_millis(1000)))
        .map_err(|e| e.to_string())?;
    s.set_read_timeout(Some(timeout)).ok();
    s.set_write_timeout(Some(timeout)).ok();
    let auth = token.map_or(String::new(), |t| format!("Authorization: Bearer {t}\r\n"));
    let req = format!(
        "{method} {path} HTTP/1.0\r\nHost: 127.0.0.1:{port}\r\n{auth}\
         Content-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}",
        body.len()
    );
    s.write_all(req.as_bytes()).map_err(|e| e.to_string())?;
    let mut resp = Vec::new();
    s.take(1 << 20).read_to_end(&mut resp).map_err(|e| e.to_string())?;
    let text = String::from_utf8_lossy(&resp);
    let (head, rest) = text.split_once("\r\n\r\n").ok_or("bad response from miner")?;
    let code = head
        .split_whitespace()
        .nth(1)
        .and_then(|c| c.parse::<u16>().ok())
        .ok_or("bad response from miner")?;
    Ok((code, rest.to_string()))
}

// pid of a DGBMiner GPU miner answering /1/summary on this port, if any.
fn probe_port(port: u16) -> Option<u32> {
    let (code, body) = http(port, "GET", "/1/summary", "", None, Duration::from_millis(800)).ok()?;
    if code != 200 {
        return None;
    }
    let v: serde_json::Value = serde_json::from_str(&body).ok()?;
    v.get("version")?;
    let pid = v.get("pid").and_then(|p| p.as_u64()).unwrap_or(0) as u32;
    // anything can answer on the port: only a dgbminer-gpu.exe process counts,
    // since Stop ends the process with this pid
    pid_is_miner(pid).then_some(pid)
}

#[cfg(windows)]
fn pid_is_miner(pid: u32) -> bool {
    use windows_sys::Win32::Foundation::CloseHandle;
    use windows_sys::Win32::System::Threading::{
        OpenProcess, QueryFullProcessImageNameW, PROCESS_NAME_WIN32, PROCESS_QUERY_LIMITED_INFORMATION,
    };
    if pid == 0 {
        return false;
    }
    unsafe {
        let h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, 0, pid);
        if h.is_null() {
            return false;
        }
        let mut buf = [0u16; 1024];
        let mut len = buf.len() as u32;
        let ok = QueryFullProcessImageNameW(h, PROCESS_NAME_WIN32, buf.as_mut_ptr(), &mut len) != 0;
        CloseHandle(h);
        ok && String::from_utf16_lossy(&buf[..len as usize])
            .rsplit('\\')
            .next()
            .is_some_and(|n| n.eq_ignore_ascii_case(MINER_EXE))
    }
}

#[cfg(not(windows))]
fn pid_is_miner(pid: u32) -> bool {
    pid != 0
}

// While this app runs no miner of its own, look for one started elsewhere
// (a command prompt, a script) on the settings' API port or the miner's
// default status port 4048, so the window can show it.
fn probe_outside_miner(app: &Arc<App>) {
    // not while the app is stopping its own miner: it still answers then
    let busy = || app.ops.try_lock().is_err();
    if busy() {
        return;
    }
    let ports = {
        let g = app.lock();
        if g.child.is_some() || g.want {
            return;
        }
        let mut p = vec![g.settings.api_port];
        if g.settings.api_port != 4048 {
            p.push(4048);
        }
        p
    };
    let found = ports.into_iter().find_map(|port| probe_port(port).map(|pid| (port, pid)));
    if busy() {
        return;
    }
    let mut g = app.lock();
    if g.child.is_some() || g.want || g.attached == found {
        return;
    }
    let msg = match found {
        Some((port, pid)) => format!("found a miner started outside the app (pid {pid}, port {port}); showing it"),
        None => "the miner started outside the app is gone".to_string(),
    };
    g.attached = found;
    gui_log(&mut g, &msg);
}

#[cfg(windows)]
fn end_process(pid: u32) -> Result<(), String> {
    use windows_sys::Win32::Foundation::CloseHandle;
    use windows_sys::Win32::System::Threading::{OpenProcess, TerminateProcess, PROCESS_TERMINATE};
    if pid == 0 {
        return Err("the miner did not report its pid".into());
    }
    unsafe {
        let h = OpenProcess(PROCESS_TERMINATE, 0, pid);
        if h.is_null() {
            return Err("no access to the process".into());
        }
        let ok = TerminateProcess(h, 0);
        CloseHandle(h);
        if ok == 0 { Err("TerminateProcess failed".into()) } else { Ok(()) }
    }
}

#[cfg(not(windows))]
fn end_process(_pid: u32) -> Result<(), String> {
    Err("not supported on this platform".into())
}

// The dashboard's link to the pool's stats page for this wallet. Only that
// site, and only a plain address in the path, so the page cannot open
// anything else on this machine.
#[tauri::command(async)]
fn open_url(url: String) -> Result<(), String> {
    const SITE: &str = "https://digihash.digibyte.io/workers/";
    let rest = url.strip_prefix(SITE).ok_or("only the pool's stats page can be opened")?;
    if rest.is_empty() || rest.len() > 100 || !rest.bytes().all(|b| b.is_ascii_alphanumeric()) {
        return Err("not a wallet address".into());
    }
    #[cfg(windows)]
    {
        Command::new("explorer.exe").arg(&url).spawn().map_err(|e| e.to_string())?;
        Ok(())
    }
    #[cfg(not(windows))]
    {
        Command::new("xdg-open").arg(&url).spawn().map_err(|e| e.to_string())?;
        Ok(())
    }
}

// The page's fetch("/1/...") lands here. Only the miner's own API on
// loopback, only GET/POST under /1/; the token is added here so the page
// never needs it. For a miner started outside the app there is no token:
// it answers reads, and refuses changes.
#[tauri::command(async)]
fn api(app: State<'_, Arc<App>>, method: String, path: String, body: Option<String>) -> Result<(u16, String), String> {
    if method != "GET" && method != "POST" {
        return Err("method not allowed".into());
    }
    if !path.starts_with("/1/") || path.len() > 256 || path.chars().any(|c| c.is_whitespace() || c.is_control()) {
        return Err("path not allowed".into());
    }
    let (port, own) = {
        let g = app.lock();
        if g.child.is_some() {
            (g.port, true)
        } else if let Some((port, _)) = g.attached {
            (port, false)
        } else {
            return Err("miner not running".into());
        }
    };
    let body = body.unwrap_or_default();
    if body.len() > 4096 {
        return Err("request too large".into());
    }
    http(port, &method, &path, &body, if own { Some(app.token.as_str()) } else { None }, Duration::from_secs(5))
}

// ------------------------------------------------------------------- main

// 128 random bits from the operating system, as 32 hex digits.
fn session_token() -> String {
    let mut b = [0u8; 16];
    getrandom::fill(&mut b).expect("the system random number generator failed");
    b.iter().map(|x| format!("{x:02x}")).collect()
}

// The value after `name` on the command line (restart_as_admin passes these).
fn arg_value(name: &str) -> Option<String> {
    let mut it = std::env::args().skip(1);
    while let Some(a) = it.next() {
        if a == name {
            return it.next();
        }
    }
    None
}

// Started by restart_as_admin: wait (at most 15 s) for the copy that started
// this one to close, so its WebView2 has let go of the shared data folder.
#[cfg(windows)]
fn wait_for_pid(pid: u32) {
    use windows_sys::Win32::Foundation::CloseHandle;
    use windows_sys::Win32::System::Threading::{OpenProcess, WaitForSingleObject, PROCESS_SYNCHRONIZE};
    unsafe {
        let h = OpenProcess(PROCESS_SYNCHRONIZE, 0, pid);
        if !h.is_null() {
            WaitForSingleObject(h, 15_000);
            CloseHandle(h);
        }
    }
    // its WebView2 helper processes end just after it
    std::thread::sleep(Duration::from_millis(1500));
}

#[cfg(not(windows))]
fn wait_for_pid(_pid: u32) {}

static ELEVATED: std::sync::LazyLock<bool> = std::sync::LazyLock::new(is_elevated);

fn main() {
    if let Some(pid) = arg_value("--wait-pid").and_then(|v| v.parse::<u32>().ok()) {
        wait_for_pid(pid);
    }
    tauri::Builder::default()
        .setup(|app| {
            let settings_path = match arg_value("--settings") {
                Some(p) if p.ends_with("settings.json") => PathBuf::from(p),
                _ => app.path().app_config_dir()?.join("settings.json"),
            };
            let settings = load_settings(&settings_path);
            // --start: restarted as administrator while mining (restart_as_admin)
            let autostart = settings.autostart || std::env::args().any(|a| a == "--start");
            let state = Arc::new(App {
                ops: Mutex::new(()),
                inner: Mutex::new(Inner {
                    settings,
                    want: false,
                    child: None,
                    port: 0,
                    started: None,
                    backoff: 0,
                    retry_at: None,
                    restarts: 0,
                    last_exit: None,
                    error: None,
                    log: VecDeque::new(),
                    seq: 0,
                    attached: None,
                }),
                token: session_token(),
                elevated: *ELEVATED,
                gpus: Mutex::new(None),
                settings_path,
                job: job::Job::new(),
            });
            supervisor(state.clone());
            if autostart {
                let mut g = state.lock();
                match spawn(&state, &mut g) {
                    Ok(()) => g.want = true,
                    Err(e) => {
                        gui_log(&mut g, &e);
                        g.error = Some(e);
                    }
                }
            }
            app.manage(state);
            fit_window(app);
            Ok(())
        })
        .invoke_handler(tauri::generate_handler![get_state, save_settings, start, stop, log_since, api, open_url, restart_as_admin, gpu_info])
        .build(tauri::generate_context!())
        .expect("error while building the GUI")
        .run(|handle, event| {
            if let tauri::RunEvent::Exit = event {
                if let Some(app) = handle.try_state::<Arc<App>>() {
                    let _ops = app.ops();
                    let mut g = app.lock();
                    g.want = false;
                    drop(stop_miner(&app, g));
                }
            }
        });
}

// The window opens at 1180x880; on a small or scaled screen (1080p at 150%
// leaves about 1280x690 usable) that runs off the bottom, taking the resize
// border with it. Shrink it to the monitor's work area and center it.
fn fit_window(app: &tauri::App) {
    let Some(w) = app.get_webview_window("main") else { return };
    let Ok(Some(m)) = w.current_monitor() else { return };
    let area = *m.work_area();
    let Ok(size) = w.outer_size() else { return };
    let max_w = area.size.width.saturating_sub(area.size.width / 20);
    let max_h = area.size.height.saturating_sub(area.size.height / 20);
    if size.width > max_w || size.height > max_h {
        let _ = w.set_size(tauri::PhysicalSize::new(size.width.min(max_w), size.height.min(max_h)));
    }
    let _ = w.center();
}

// ------------------------------------------------------------- job object

#[cfg(windows)]
mod job {
    use std::os::windows::io::AsRawHandle;
    use windows_sys::Win32::Foundation::HANDLE;
    use windows_sys::Win32::System::JobObjects::{
        AssignProcessToJobObject, CreateJobObjectW, JobObjectExtendedLimitInformation, SetInformationJobObject,
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION, JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE,
    };

    // Every miner we start goes into this job; the job is closed when the
    // GUI process ends (however it ends), which kills the miner with it.
    pub struct Job(HANDLE);
    unsafe impl Send for Job {}
    unsafe impl Sync for Job {}

    impl Job {
        pub fn new() -> Job {
            unsafe {
                let h = CreateJobObjectW(std::ptr::null(), std::ptr::null());
                if !h.is_null() {
                    let mut info: JOBOBJECT_EXTENDED_LIMIT_INFORMATION = std::mem::zeroed();
                    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                    SetInformationJobObject(
                        h,
                        JobObjectExtendedLimitInformation,
                        &info as *const _ as *const _,
                        std::mem::size_of::<JOBOBJECT_EXTENDED_LIMIT_INFORMATION>() as u32,
                    );
                }
                Job(h)
            }
        }
        pub fn add(&self, child: &std::process::Child) {
            if !self.0.is_null() {
                unsafe {
                    AssignProcessToJobObject(self.0, child.as_raw_handle() as HANDLE);
                }
            }
        }
    }
}

#[cfg(not(windows))]
mod job {
    pub struct Job;
    impl Job {
        pub fn new() -> Job {
            Job
        }
        pub fn add(&self, _child: &std::process::Child) {}
    }
}
