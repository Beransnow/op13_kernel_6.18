mod abi;
mod correlate;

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
}

extern "C" fn on_event(ctx: *mut c_void, ev_ptr: *const XrayEvent) {
    if ctx.is_null() || ev_ptr.is_null() {
        return;
    }
    let c = unsafe { &mut *(ctx as *mut CaptureCtx) };
    let rec = StallRecord::from(unsafe { &*ev_ptr });

    if c.live_print {
        let _ = writeln!(io::stdout(), "[xray] {}", rec.summary());
    }
    if let Some(ref mut f) = c.log_file {
        let line = rec.format_log_line();
        if writeln!(f, "{}", line).is_ok() {
            c.written_bytes += (line.len() + 1) as u64;
            if c.max_bytes > 0 && c.written_bytes >= c.max_bytes {
                if let Some(ref p) = c.log_path {
                    let prev = format!("{}.1", p);
                    let _ = fs::rename(p, &prev);
                    if let Ok(nf) = OpenOptions::new().create(true).write(true).truncate(true).open(p) {
                        *f = nf;
                        c.written_bytes = 0;
                    }
                }
            }
        }
    }
    if c.events.len() < c.max_events {
        c.events.push(rec);
    }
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

fn parse_common_opts(args: &[String], cfg: &mut XrayCfg) -> Result<(Option<String>, u64, bool), String> {
    let mut out_path: Option<String> = None;
    let mut max_kb: u64 = 2048;
    let mut live_print = false;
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
            "--pid" => {
                i += 1;
                cfg.filter_tgid = args.get(i).ok_or("--pid needs value")?.parse().map_err(|_| "bad --pid")?;
            }
            "--out" => {
                i += 1;
                out_path = Some(args.get(i).ok_or("--out needs path")?.clone());
            }
            "--max-kb" => {
                i += 1;
                max_kb = args.get(i).ok_or("--max-kb needs value")?.parse().map_err(|_| "bad --max-kb")?;
            }
            "--live" => live_print = true,
            other => return Err(format!("unknown option '{}'", other)),
        }
        i += 1;
    }
    Ok((out_path, max_kb, live_print))
}

fn read_power_summary(h: *mut XrayHandle, dur_s: f64) -> String {
    let mut out = String::new();
    let mut pv = ProcVec { items: Vec::new() };
    unsafe { xray_ffi_iter_procs(h, on_proc, &mut pv as *mut _ as *mut c_void) };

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

fn read_sysfs_u32(path: &str) -> u32 {
    fs::read_to_string(path)
        .ok()
        .and_then(|s| s.trim().parse::<u32>().ok())
        .unwrap_or(0)
}

fn cmd_verify() -> i32 {
    let cfg = XrayCfg {
        sched_thresh_us: 1000,
        binder_thresh_us: 2000,
        gpu_thresh_us: 2000,
        io_thresh_us: 2000,
        reclaim_thresh_us: 500,
        filter_tgid: 0,
    };
    let mut ctx = CaptureCtx {
        events: Vec::new(),
        max_events: 256,
        log_file: None,
        log_path: None,
        max_bytes: 0,
        written_bytes: 0,
        live_print: false,
    };
    let mut attached = 0;
    let mut total = 0;
    let h = unsafe {
        xray_ffi_open(&cfg, on_event, &mut ctx as *mut _ as *mut c_void, &mut attached, &mut total)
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

    let ok = attached == total && total >= 14 && st.switches > 0;
    println!(
        "chaos-xray verify: {} (tp={}/{} switches={} binder_tx={} gpu_batches={} block_reqs={} ws={} gpu={}MHz/{}% stalls_captured={} rb_drops={})",
        if ok { "OK" } else { "WARN" },
        attached, total, st.switches, st.binder_tx, st.gpu_batches,
        st.block_reqs, st.ws_events, st.gpu_freq_mhz, st.gpu_busy_pct,
        ctx.events.len(), st.rb_drops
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
    let (out_path, max_kb, live_print) = match parse_common_opts(&args[opt_start..], &mut cfg) {
        Ok(v) => v,
        Err(e) => {
            eprintln!("chaos-xray: {}", e);
            return 2;
        }
    };

    let log_file = if let Some(ref p) = out_path {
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
        log_path: out_path.clone(),
        max_bytes: max_kb * 1024,
        written_bytes: 0,
        live_print,
    };
    let mut attached = 0;
    let mut total = 0;
    let h = unsafe {
        xray_ffi_open(&cfg, on_event, &mut ctx as *mut _ as *mut c_void, &mut attached, &mut total)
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
        "=== chaos-xray snap ({:.1}s, tp={}/{}) ===\n\
         totals: switches={} binder_tx={} gpu_batches={} block_reqs={} ws={} rb_drops={}\n\
         gpu: freq={}MHz busy={}% therm_cap={}MHz\n\
         thresholds: sched>={}ms binder>={}ms gpu>={}ms io>={}ms reclaim>={}ms",
        elapsed_s, attached, total,
        st.switches, st.binder_tx, st.gpu_batches, st.block_reqs, st.ws_events, st.rb_drops,
        st.gpu_freq_mhz, st.gpu_busy_pct, st.gpu_therm_mhz,
        cfg.sched_thresh_us / 1000, cfg.binder_thresh_us / 1000,
        cfg.gpu_thresh_us / 1000, cfg.io_thresh_us / 1000, cfg.reclaim_thresh_us / 1000
    );
    print!("{}", render_stall_report(&ctx.events, 8));
    print!("{}", power);
    if let Some(p) = out_path {
        println!("saved events -> {}", p);
    }
    0
}

fn cmd_watch(args: &[String]) -> i32 {
    let mut cfg = XrayCfg::default();
    let (out_opt, max_kb, live_print) = match parse_common_opts(args, &mut cfg) {
        Ok(v) => v,
        Err(e) => {
            eprintln!("chaos-xray: {}", e);
            return 2;
        }
    };
    let out_path = out_opt.unwrap_or_else(|| DEFAULT_LOG_PATH.to_string());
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
        max_bytes: max_kb * 1024,
        written_bytes: existing,
        live_print,
    };
    let mut attached = 0;
    let mut total = 0;
    let h = unsafe {
        xray_ffi_open(&cfg, on_event, &mut ctx as *mut _ as *mut c_void, &mut attached, &mut total)
    };
    if h.is_null() {
        eprintln!("chaos-xray: failed to load BPF blackbox (need root)");
        return 1;
    }

    println!(
        "chaos-xray watch: active (tp={}/{} log={} max_kb={})",
        attached, total, out_path, max_kb
    );
    while !STOP_FLAG.load(Ordering::SeqCst) {
        let _ = unsafe { xray_ffi_poll(h, 500) };
    }
    unsafe { xray_ffi_close(h) };
    0
}

fn cmd_report(args: &[String]) -> i32 {
    let path = args.first().map(|s| s.as_str()).unwrap_or(DEFAULT_LOG_PATH);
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
    print!("{}", render_stall_report(&events, 12));
    0
}

fn usage() {
    let _ = writeln!(
        io::stderr(),
        "chaos-xray v1.0 (Rust + CO-RE eBPF stall & power blackbox)\n\
         usage:\n\
         \x20 chaos-xray verify\n\
         \x20 chaos-xray snap [seconds] [--sched-ms N] [--binder-ms N] [--gpu-ms N] [--io-ms N] [--reclaim-ms N] [--pid N] [--out FILE] [--live]\n\
         \x20 chaos-xray watch [--out FILE] [--max-kb N] [--sched-ms N] [--binder-ms N] [--gpu-ms N] [--io-ms N] [--reclaim-ms N] [--live]\n\
         \x20 chaos-xray report [FILE]"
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

    #[test]
    fn test_log_roundtrip_and_chain_correlation() {
        let e1 = StallRecord {
            ts_ns: 1_000_000_000,
            kind: EV_GPU_WAIT,
            delay_us: 12500,
            pid: 2891,
            tgid: 2891,
            peer_pid: 0,
            hog_pid: 0,
            cpu: 2,
            aux0: 42,
            aux1: 525,
            aux2: 88,
            comm: "surfaceflinger".into(),
            peer_comm: "-".into(),
            hog_comm: "-".into(),
        };
        let e2 = StallRecord {
            ts_ns: 1_018_000_000,
            kind: EV_BINDER_STALL,
            delay_us: 9100,
            pid: 4386,
            tgid: 4386,
            peer_pid: 2891,
            hog_pid: 2900,
            cpu: 3,
            aux0: 7,
            aux1: 0,
            aux2: 0,
            comm: "system_server".into(),
            peer_comm: "surfaceflinger".into(),
            hog_comm: "-".into(),
        };
        let e3 = StallRecord {
            ts_ns: 2_500_000_000,
            kind: EV_SCHED_STALL,
            delay_us: 6400,
            pid: 1001,
            tgid: 1001,
            peer_pid: 4386,
            hog_pid: 11236,
            cpu: 1,
            aux0: 110,
            aux1: 0,
            aux2: 0,
            comm: "RenderThread".into(),
            peer_comm: "system_server".into(),
            hog_comm: "scene-daemon".into(),
        };

        let line = e1.format_log_line();
        let parsed = StallRecord::parse_log_line(&line).expect("parse roundtrip");
        assert_eq!(parsed.delay_us, 12500);
        assert_eq!(parsed.comm, "surfaceflinger");

        let chains = build_causal_chains(vec![e3.clone(), e1.clone(), e2.clone()], 50);
        assert_eq!(chains.len(), 2);
        assert_eq!(chains[0].events.len(), 2);
        assert_eq!(chains[0].max_delay_us, 12500);

        let rep = render_stall_report(&[e1, e2, e3], 5);
        assert!(rep.contains("GPU_WAIT"));
        assert!(rep.contains("BINDER"));
        assert!(rep.contains("scene-daemon"));
    }
}
