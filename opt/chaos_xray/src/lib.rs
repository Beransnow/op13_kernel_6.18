mod abi;
mod correlate;

use std::collections::VecDeque;
use std::ffi::{c_void, CStr};
use std::fmt::Write as _;
use std::fs::{self, File, OpenOptions};
use std::io::{self, BufRead, BufReader, Write};
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::time::{Duration, Instant};

use abi::*;
use correlate::*;

const DEFAULT_LOG_PATH: &str = "/data/adb/chaos_xray/events.log";
const JANK_PRE_WINDOW_NS: u64 = 55_000_000;
const JANK_POST_WINDOW_NS: u64 = 15_000_000;

static STOP_FLAG: AtomicBool = AtomicBool::new(false);

extern "C" fn on_sig(_sig: i32) {
    STOP_FLAG.store(true, Ordering::SeqCst);
}

struct CaptureCtx {
    events: Vec<StallRecord>,
    max_events: usize,
    log_file: Option<File>,
    log_path: Option<String>,
    max_bytes: u64,
    written_bytes: u64,
    live_print: bool,
    jank_only: bool,
    pre_ring: VecDeque<StallRecord>,
    post_until_ns: u64,
}

impl CaptureCtx {
    fn emit_record(&mut self, rec: &StallRecord) {
        if self.live_print {
            let _ = writeln!(io::stdout(), "[xray] {}", rec.summary());
        }
        if let Some(ref mut f) = self.log_file {
            let line = rec.format_log_line();
            if writeln!(f, "{}", line).is_ok() {
                self.written_bytes += (line.len() + 1) as u64;
                if self.max_bytes > 0 && self.written_bytes >= self.max_bytes {
                    if let Some(ref p) = self.log_path {
                        let prev = format!("{}.1", p);
                        let _ = fs::rename(p, &prev);
                        if let Ok(nf) = OpenOptions::new().create(true).write(true).truncate(true).open(p) {
                            *f = nf;
                            self.written_bytes = 0;
                        }
                    }
                }
            }
        }
        if self.events.len() < self.max_events {
            self.events.push(rec.clone());
        }
    }

    fn handle_record(&mut self, rec: StallRecord) {
        if !self.jank_only {
            self.emit_record(&rec);
            return;
        }
        if rec.kind == EV_FRAME_JANK {
            let cutoff = rec.ts_ns.saturating_sub(JANK_PRE_WINDOW_NS);
            while let Some(front) = self.pre_ring.front() {
                if front.ts_ns < cutoff {
                    self.pre_ring.pop_front();
                } else {
                    break;
                }
            }
            while let Some(prev) = self.pre_ring.pop_front() {
                self.emit_record(&prev);
            }
            self.post_until_ns = rec.ts_ns.saturating_add(JANK_POST_WINDOW_NS);
            self.emit_record(&rec);
        } else if rec.ts_ns <= self.post_until_ns {
            self.emit_record(&rec);
        } else {
            let cutoff = rec.ts_ns.saturating_sub(JANK_PRE_WINDOW_NS);
            while let Some(front) = self.pre_ring.front() {
                if front.ts_ns < cutoff || self.pre_ring.len() >= 128 {
                    self.pre_ring.pop_front();
                } else {
                    break;
                }
            }
            self.pre_ring.push_back(rec);
        }
    }
}

extern "C" fn on_event(ctx: *mut c_void, ev_ptr: *const XrayEvent) {
    if ctx.is_null() || ev_ptr.is_null() {
        return;
    }
    let c = unsafe { &mut *(ctx as *mut CaptureCtx) };
    let rec = StallRecord::from(unsafe { &*ev_ptr });
    c.handle_record(rec);
}

struct ProcVec {
    items: Vec<(u32, XrayProcStat)>,
}

extern "C" fn on_proc(ctx: *mut c_void, tgid: u32, st: *const XrayProcStat) {
    if ctx.is_null() || st.is_null() {
        return;
    }
    let v = unsafe { &mut *(ctx as *mut ProcVec) };
    v.items.push((tgid, unsafe { *st }));
}

struct WsVec {
    items: Vec<(String, XrayWsStat)>,
}

extern "C" fn on_ws(ctx: *mut c_void, key: *const XrayWsKey, st: *const XrayWsStat) {
    if ctx.is_null() || key.is_null() || st.is_null() {
        return;
    }
    let v = unsafe { &mut *(ctx as *mut WsVec) };
    let name = cstr_buf(unsafe { &(*key).name });
    v.items.push((name, unsafe { *st }));
}

struct CliOpts {
    out_path: Option<String>,
    max_kb: u64,
    live_print: bool,
    jank_only: bool,
}

fn parse_common_opts(args: &[String], cfg: &mut XrayCfg) -> Result<CliOpts, String> {
    let mut opts = CliOpts {
        out_path: None,
        max_kb: 2048,
        live_print: false,
        jank_only: false,
    };
    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--sched-ms" => {
                i += 1;
                let v: u32 = args.get(i).ok_or("--sched-ms needs value")?.parse().map_err(|_| "bad --sched-ms")?;
                cfg.sched_thresh_us = v.saturating_mul(1000);
            }
            "--binder-ms" => {
                i += 1;
                let v: u32 = args.get(i).ok_or("--binder-ms needs value")?.parse().map_err(|_| "bad --binder-ms")?;
                cfg.binder_thresh_us = v.saturating_mul(1000);
            }
            "--gpu-ms" => {
                i += 1;
                let v: u32 = args.get(i).ok_or("--gpu-ms needs value")?.parse().map_err(|_| "bad --gpu-ms")?;
                cfg.gpu_thresh_us = v.saturating_mul(1000);
            }
            "--io-ms" => {
                i += 1;
                let v: u32 = args.get(i).ok_or("--io-ms needs value")?.parse().map_err(|_| "bad --io-ms")?;
                cfg.io_thresh_us = v.saturating_mul(1000);
            }
            "--reclaim-ms" => {
                i += 1;
                let v: u32 = args.get(i).ok_or("--reclaim-ms needs value")?.parse().map_err(|_| "bad --reclaim-ms")?;
                cfg.reclaim_thresh_us = v.saturating_mul(1000);
            }
            "--frame-ms" => {
                i += 1;
                let v: u32 = args.get(i).ok_or("--frame-ms needs value")?.parse().map_err(|_| "bad --frame-ms")?;
                cfg.frame_thresh_us = v.saturating_mul(1000);
            }
            "--pid" => {
                i += 1;
                cfg.filter_tgid = args.get(i).ok_or("--pid needs value")?.parse().map_err(|_| "bad --pid")?;
            }
            "--out" => {
                i += 1;
                opts.out_path = Some(args.get(i).ok_or("--out needs path")?.clone());
            }
            "--max-kb" => {
                i += 1;
                opts.max_kb = args.get(i).ok_or("--max-kb needs value")?.parse().map_err(|_| "bad --max-kb")?;
            }
            "--live" => opts.live_print = true,
            "--jank-only" => opts.jank_only = true,
            other => return Err(format!("unknown option '{}'", other)),
        }
        i += 1;
    }
    Ok(opts)
}

fn read_sysfs_u32(path: &str) -> u32 {
    fs::read_to_string(path)
        .ok()
        .and_then(|s| s.trim().parse::<u32>().ok())
        .unwrap_or(0)
}

fn read_power_summary(h: *mut XrayHandle, dur_s: f64) -> String {
    let mut out = String::new();
    let mut pv = ProcVec { items: Vec::new() };
    unsafe { xray_ffi_iter_procs(h, on_proc, &mut pv as *mut _ as *mut c_void) };

    let mut frame_procs: Vec<(u32, XrayProcStat)> = pv.items.iter().copied().filter(|(_, p)| p.frames > 0).collect();
    if !frame_procs.is_empty() {
        frame_procs.sort_by(|a, b| b.1.frames.cmp(&a.1.frames));
        let _ = writeln!(out, "--- Rendered Apps (libgui uprobe, {:.1}s) ---", dur_s);
        for (tgid, ps) in frame_procs.iter().take(6) {
            let fps = if dur_s > 0.0 { ps.frames as f64 / dur_s } else { 0.0 };
            let jpct = if ps.frames > 0 { (ps.frame_janks as f64 / ps.frames as f64) * 100.0 } else { 0.0 };
            let _ = writeln!(
                out,
                "  {:<18} pid={:<6} frames={:<5} ({:5.1} fps) janks={:<4} ({:4.1}%)",
                cstr_buf(&ps.comm), tgid, ps.frames, fps, ps.frame_janks, jpct
            );
        }
    }

    pv.items.sort_by(|a, b| b.1.cpu_ns.cmp(&a.1.cpu_ns));
    let _ = writeln!(out, "--- Top CPU Consumers ({:.1}s window) ---", dur_s);
    for (tgid, ps) in pv.items.iter().take(10) {
        if ps.cpu_ns < 500_000 {
            continue;
        }
        let cpu_ms = ps.cpu_ns as f64 / 1_000_000.0;
        let pct = if dur_s > 0.0 { (cpu_ms / (dur_s * 1000.0)) * 100.0 } else { 0.0 };
        let stalls = ps.sched_stalls + ps.binder_stalls + ps.gpu_stalls + ps.io_stalls + ps.reclaim_stalls;
        let _ = writeln!(
            out,
            "  {:<18} pid={:<6} cpu={:7.1}ms ({:5.1}%) wakeups={:<6} stalls={}",
            cstr_buf(&ps.comm), tgid, cpu_ms, pct, ps.wakeups, stalls
        );
    }

    pv.items.sort_by(|a, b| b.1.wakeups.cmp(&a.1.wakeups));
    let _ = writeln!(out, "--- Top Wakeup Generators ---");
    for (tgid, ps) in pv.items.iter().take(8) {
        if ps.wakeups == 0 {
            continue;
        }
        let rate = if dur_s > 0.0 { ps.wakeups as f64 / dur_s } else { 0.0 };
        let _ = writeln!(
            out,
            "  {:<18} pid={:<6} wakeups={:<7} ({:6.1}/s)",
            cstr_buf(&ps.comm), tgid, ps.wakeups, rate
        );
    }

    let mut wv = WsVec { items: Vec::new() };
    unsafe { xray_ffi_iter_ws(h, on_ws, &mut wv as *mut _ as *mut c_void) };
    wv.items.sort_by(|a, b| b.1.count.cmp(&a.1.count));
    if !wv.items.is_empty() {
        let _ = writeln!(out, "--- Top Kernel Wakeup Sources ---");
        for (name, ws) in wv.items.iter().take(8) {
            let _ = writeln!(out, "  {:<32} activations={}", name, ws.count);
        }
    }
    out
}

fn cmd_verify() -> i32 {
    let cfg = XrayCfg {
        sched_thresh_us: 1000,
        binder_thresh_us: 2000,
        gpu_thresh_us: 2000,
        io_thresh_us: 2000,
        reclaim_thresh_us: 500,
        frame_thresh_us: 12000,
        filter_tgid: 0,
        pad: 0,
    };
    let mut ctx = CaptureCtx {
        events: Vec::new(),
        max_events: 256,
        log_file: None,
        log_path: None,
        max_bytes: 0,
        written_bytes: 0,
        live_print: false,
        jank_only: false,
        pre_ring: VecDeque::new(),
        post_until_ns: 0,
    };
    let mut attached = 0;
    let mut total = 0;
    let mut uprobe_ok = 0;
    let h = unsafe {
        xray_ffi_open(
            &cfg, on_event, &mut ctx as *mut _ as *mut c_void,
            &mut attached, &mut total, &mut uprobe_ok,
        )
    };
    if h.is_null() {
        eprintln!("chaos-xray verify: FAIL (bpf load failed)");
        return 1;
    }

    let t0 = Instant::now();
    while t0.elapsed() < Duration::from_millis(1200) {
        let _ = unsafe { xray_ffi_poll(h, 100) };
    }
    let mut st = XrayGlobalStats::default();
    let _ = unsafe { xray_ffi_read_stats(h, &mut st) };
    unsafe { xray_ffi_close(h) };
    if st.gpu_freq_mhz == 0 {
        st.gpu_freq_mhz = read_sysfs_u32("/sys/class/kgsl/kgsl-3d0/clock_mhz");
    }

    let ok = attached == total && total >= 14 && uprobe_ok == 1 && st.switches > 0;
    println!(
        "chaos-xray verify: {} (tp={}/{} uprobe={}/1 frames={} janks={} switches={} binder_tx={} gpu_batches={} block_reqs={} ws={} gpu={}MHz/{}% stalls={} rb_drops={})",
        if ok { "OK" } else { "WARN" },
        attached, total, uprobe_ok, st.frames_total, st.ev_frame_jank,
        st.switches, st.binder_tx, st.gpu_batches, st.block_reqs, st.ws_events,
        st.gpu_freq_mhz, st.gpu_busy_pct, ctx.events.len(), st.rb_drops
    );
    if ok { 0 } else { 1 }
}

fn cmd_snap(args: &[String]) -> i32 {
    let mut dur_s: u64 = 10;
    let mut opt_start = 0;
    if let Some(first) = args.first() {
        if !first.starts_with('-') {
            match first.parse::<u64>() {
                Ok(v) if v >= 1 && v <= 3600 => {
                    dur_s = v;
                    opt_start = 1;
                }
                _ => {
                    eprintln!("chaos-xray: invalid duration '{}'", first);
                    return 2;
                }
            }
        }
    }

    let mut cfg = XrayCfg::default();
    let opts = match parse_common_opts(&args[opt_start..], &mut cfg) {
        Ok(v) => v,
        Err(e) => {
            eprintln!("chaos-xray: {}", e);
            return 2;
        }
    };

    let log_file = if let Some(ref p) = opts.out_path {
        if let Some(parent) = Path::new(p).parent() {
            let _ = fs::create_dir_all(parent);
        }
        match OpenOptions::new().create(true).write(true).truncate(true).open(p) {
            Ok(f) => Some(f),
            Err(e) => {
                eprintln!("chaos-xray: cannot open {}: {}", p, e);
                return 1;
            }
        }
    } else {
        None
    };

    STOP_FLAG.store(false, Ordering::SeqCst);
    unsafe {
        signal(2, on_sig);
        signal(15, on_sig);
    }

    let mut ctx = CaptureCtx {
        events: Vec::new(),
        max_events: 8192,
        log_file,
        log_path: opts.out_path.clone(),
        max_bytes: opts.max_kb * 1024,
        written_bytes: 0,
        live_print: opts.live_print,
        jank_only: opts.jank_only,
        pre_ring: VecDeque::new(),
        post_until_ns: 0,
    };
    let mut attached = 0;
    let mut total = 0;
    let mut uprobe_ok = 0;
    let h = unsafe {
        xray_ffi_open(
            &cfg, on_event, &mut ctx as *mut _ as *mut c_void,
            &mut attached, &mut total, &mut uprobe_ok,
        )
    };
    if h.is_null() {
        eprintln!("chaos-xray: failed to load BPF blackbox (need root)");
        return 1;
    }

    let t0 = Instant::now();
    let target = Duration::from_secs(dur_s);
    while !STOP_FLAG.load(Ordering::SeqCst) && t0.elapsed() < target {
        let _ = unsafe { xray_ffi_poll(h, 200) };
    }
    let elapsed_s = t0.elapsed().as_secs_f64();

    let mut st = XrayGlobalStats::default();
    let _ = unsafe { xray_ffi_read_stats(h, &mut st) };
    if st.gpu_freq_mhz == 0 {
        st.gpu_freq_mhz = read_sysfs_u32("/sys/class/kgsl/kgsl-3d0/clock_mhz");
    }
    let power = read_power_summary(h, elapsed_s);
    unsafe { xray_ffi_close(h) };

    println!(
        "=== chaos-xray snap ({:.1}s, tp={}/{} uprobe={}/1{}) ===\n\
         frames: total={} janks={} last={:.2}ms max={:.2}ms\n\
         totals: switches={} binder_tx={} gpu_batches={} block_reqs={} ws={} rb_drops={}\n\
         gpu: freq={}MHz busy={}% therm_cap={}MHz\n\
         thresholds: frame>={}ms sched>={}ms binder>={}ms gpu>={}ms io>={}ms reclaim>={}ms",
        elapsed_s, attached, total, uprobe_ok,
        if opts.jank_only { " jank-only" } else { "" },
        st.frames_total, st.ev_frame_jank,
        st.last_frame_us as f64 / 1000.0, st.max_frame_us as f64 / 1000.0,
        st.switches, st.binder_tx, st.gpu_batches, st.block_reqs, st.ws_events, st.rb_drops,
        st.gpu_freq_mhz, st.gpu_busy_pct, st.gpu_therm_mhz,
        cfg.frame_thresh_us / 1000, cfg.sched_thresh_us / 1000, cfg.binder_thresh_us / 1000,
        cfg.gpu_thresh_us / 1000, cfg.io_thresh_us / 1000, cfg.reclaim_thresh_us / 1000
    );
    print!("{}", render_stall_report(&ctx.events, 8, opts.jank_only));
    print!("{}", power);
    if let Some(p) = opts.out_path {
        println!("saved events -> {}", p);
    }
    0
}

fn cmd_watch(args: &[String]) -> i32 {
    let mut cfg = XrayCfg::default();
    let opts = match parse_common_opts(args, &mut cfg) {
        Ok(v) => v,
        Err(e) => {
            eprintln!("chaos-xray: {}", e);
            return 2;
        }
    };
    let out_path = opts.out_path.unwrap_or_else(|| DEFAULT_LOG_PATH.to_string());
    if let Some(parent) = Path::new(&out_path).parent() {
        let _ = fs::create_dir_all(parent);
    }
    let existing = fs::metadata(&out_path).map(|m| m.len()).unwrap_or(0);
    let log_file = match OpenOptions::new().create(true).append(true).open(&out_path) {
        Ok(f) => f,
        Err(e) => {
            eprintln!("chaos-xray: cannot open {}: {}", out_path, e);
            return 1;
        }
    };

    STOP_FLAG.store(false, Ordering::SeqCst);
    unsafe {
        signal(2, on_sig);
        signal(15, on_sig);
    }

    let mut ctx = CaptureCtx {
        events: Vec::new(),
        max_events: 0,
        log_file: Some(log_file),
        log_path: Some(out_path.clone()),
        max_bytes: opts.max_kb * 1024,
        written_bytes: existing,
        live_print: opts.live_print,
        jank_only: opts.jank_only,
        pre_ring: VecDeque::new(),
        post_until_ns: 0,
    };
    let mut attached = 0;
    let mut total = 0;
    let mut uprobe_ok = 0;
    let h = unsafe {
        xray_ffi_open(
            &cfg, on_event, &mut ctx as *mut _ as *mut c_void,
            &mut attached, &mut total, &mut uprobe_ok,
        )
    };
    if h.is_null() {
        eprintln!("chaos-xray: failed to load BPF blackbox (need root)");
        return 1;
    }

    println!(
        "chaos-xray watch: active (tp={}/{} uprobe={}/1 jank_only={} log={} max_kb={})",
        attached, total, uprobe_ok, opts.jank_only, out_path, opts.max_kb
    );
    while !STOP_FLAG.load(Ordering::SeqCst) {
        let _ = unsafe { xray_ffi_poll(h, 500) };
    }
    unsafe { xray_ffi_close(h) };
    0
}

fn cmd_report(args: &[String]) -> i32 {
    let mut path = DEFAULT_LOG_PATH;
    let mut jank_only = false;
    for a in args {
        if a == "--jank-only" {
            jank_only = true;
        } else if !a.starts_with('-') {
            path = a.as_str();
        }
    }
    let f = match File::open(path) {
        Ok(f) => f,
        Err(e) => {
            eprintln!("chaos-xray report: cannot open {}: {}", path, e);
            return 1;
        }
    };
    let mut events = Vec::new();
    for line in BufReader::new(f).lines().map_while(Result::ok) {
        if let Some(ev) = StallRecord::parse_log_line(&line) {
            events.push(ev);
        }
    }
    println!("=== chaos-xray report ({}, {} events) ===", path, events.len());
    print!("{}", render_stall_report(&events, 12, jank_only));
    0
}

fn usage() {
    let _ = writeln!(
        io::stderr(),
        "chaos-xray v2.0 (Rust + CO-RE eBPF + libgui uprobe true-jank blackbox)\n\
         usage:\n\
         \x20 chaos-xray verify\n\
         \x20 chaos-xray snap [seconds] [--jank-only] [--frame-ms N] [--sched-ms N] [--binder-ms N] [--gpu-ms N] [--io-ms N] [--reclaim-ms N] [--pid N] [--out FILE] [--live]\n\
         \x20 chaos-xray watch [--jank-only] [--frame-ms N] [--out FILE] [--max-kb N] [--live]\n\
         \x20 chaos-xray report [FILE] [--jank-only]"
    );
}

#[no_mangle]
pub extern "C" fn xray_rust_main(argc: i32, argv: *const *const u8) -> i32 {
    let mut args = Vec::new();
    if argc > 1 && !argv.is_null() {
        for i in 1..(argc as isize) {
            let p = unsafe { *argv.offset(i) };
            if !p.is_null() {
                if let Ok(s) = unsafe { CStr::from_ptr(p as *const _) }.to_str() {
                    args.push(s.to_string());
                }
            }
        }
    }
    let Some(cmd) = args.first().map(|s| s.as_str()) else {
        usage();
        return 2;
    };
    match cmd {
        "verify" => cmd_verify(),
        "snap" => cmd_snap(&args[1..]),
        "watch" => cmd_watch(&args[1..]),
        "report" => cmd_report(&args[1..]),
        "-h" | "--help" | "help" => {
            usage();
            0
        }
        other => {
            eprintln!("chaos-xray: unknown command '{}'", other);
            usage();
            2
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mk(ts_ms: u64, kind: u32, delay_us: u32, comm: &str) -> StallRecord {
        StallRecord {
            ts_ns: ts_ms * 1_000_000,
            kind,
            delay_us,
            pid: 2891,
            tgid: 2891,
            peer_pid: 4386,
            hog_pid: 11236,
            cpu: 2,
            aux0: 8333,
            aux1: 443,
            aux2: 72,
            comm: comm.into(),
            peer_comm: "system_server".into(),
            hog_comm: "scene-daemon".into(),
        }
    }

    #[test]
    fn test_log_roundtrip_and_jank_anchored_chains() {
        let e1 = mk(1000, EV_SCHED_STALL, 5200, "RenderThread");
        let e2 = mk(1020, EV_FRAME_JANK, 19400, "RenderThread");
        let e3 = mk(2500, EV_BINDER_STALL, 25000, "bg_worker");

        let line = e2.format_log_line();
        let parsed = StallRecord::parse_log_line(&line).expect("parse roundtrip");
        assert_eq!(parsed.kind, EV_FRAME_JANK);
        assert_eq!(parsed.delay_us, 19400);

        let chains = build_causal_chains(vec![e3.clone(), e1.clone(), e2.clone()], 50);
        assert_eq!(chains.len(), 2);
        assert!(chains[0].has_jank);
        assert_eq!(chains[0].events.len(), 2);

        let rep = render_stall_report(&[e1, e2, e3], 5, true);
        assert!(rep.contains("JANK Chain #1"));
        assert!(rep.contains("FRAME_JANK"));
    }

    #[test]
    fn test_jank_only_pre_post_ring_filter() {
        let mut ctx = CaptureCtx {
            events: Vec::new(),
            max_events: 64,
            log_file: None,
            log_path: None,
            max_bytes: 0,
            written_bytes: 0,
            live_print: false,
            jank_only: true,
            pre_ring: VecDeque::new(),
            post_until_ns: 0,
        };
        ctx.handle_record(mk(100, EV_SCHED_STALL, 4000, "too_old"));
        ctx.handle_record(mk(980, EV_BINDER_STALL, 9000, "pre_cause"));
        ctx.handle_record(mk(1000, EV_FRAME_JANK, 18500, "RenderThread"));
        ctx.handle_record(mk(1010, EV_GPU_WAIT, 8500, "post_tail"));
        ctx.handle_record(mk(1200, EV_SCHED_STALL, 5000, "later_noise"));

        assert_eq!(ctx.events.len(), 3);
        assert_eq!(ctx.events[0].comm, "pre_cause");
        assert_eq!(ctx.events[1].kind, EV_FRAME_JANK);
        assert_eq!(ctx.events[2].comm, "post_tail");
    }
}
