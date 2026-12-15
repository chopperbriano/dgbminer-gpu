// The window shows the miner's own dashboard (web/dashboard.html) with one
// extra script, gui.js, that adds the start/stop, settings and log panels
// and routes the page's /1/* API calls through the Rust side. Generate
// ui/index.html from the dashboard so the two never drift apart.
use std::fs;

fn main() {
    let src = "../web/dashboard.html";
    println!("cargo:rerun-if-changed={src}");
    let html = fs::read_to_string(src).expect("read web/dashboard.html");
    let anchor = "<meta charset=\"utf-8\">";
    assert!(html.contains(anchor), "dashboard.html: no <meta charset> to anchor gui.js");
    let out = html.replacen(anchor, &format!("{anchor}\n<script src=\"gui.js\"></script>"), 1);
    let dst = "ui/index.html";
    if fs::read_to_string(dst).ok().as_deref() != Some(out.as_str()) {
        fs::write(dst, out).expect("write ui/index.html");
    }
    tauri_build::build()
}
