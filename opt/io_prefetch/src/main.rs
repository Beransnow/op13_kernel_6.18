mod daemon;
mod ebpf;
mod profile;
mod sys;
mod uring;

use std::collections::{HashSet, VecDeque};
use std::env;
use std::fs::{self, File, OpenOptions};
use std::io::{self, Read, Seek, SeekFrom, Write};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::os::unix::io::AsRawFd;

use daemon::{cmd_daemon, PRE_CONFIRM_MS, REC_SLOTS};
use ebpf::{EbpfRec, EbpfTrigger, EVNAME, LEARN_UID_MIN, TRACE_ROOT};
use profile::{
    build_rec_fs, parse_tracefs_event, prof_load_file, profile_finalize, read_psi_state,
    rec_fs_to_prof, Ev, ScanState, LEARN_DURATION_MS, LEARN_MAX_PROFILES, LEARN_MIN_BYTES,
    LEARN_MIN_EXTENTS, LOGFILE, MAX_PREFETCH_BYTES, PROF_DIR, SCAN_INTERVAL_MS,
};
use sys::{
    fadvise_or_readahead, install_signal_handlers, local_timestamp, now_ms, poll, read,
    stop_requested, touch_mtime, PollFd, EAGAIN, EINTR, O_NONBLOCK, POLLIN,
};
use uring::{IoUring, IpSqe};

const INST_NAME: &str = "io_prefetch";
const KERNEL_PREFETCH_PROC: &str = "/proc/coldstart_prefetch";
const SQ_BATCH: usize = 64;
const FD_CACHE_MAX: usize = 256;
const RING_ENTRIES: u32 = 128;
const LOG_MAX_BYTES: u64 = 102400;
const LOG_KEEP_BYTES: u64 = 51200;

fn log_roll() {
    let Ok(meta) = fs::metadata(LOGFILE) else { return };
    if meta.len() <= LOG_MAX_BYTES {
        return;
    }
    let Ok(mut f) = File::open(LOGFILE) else { return };
    let skip = meta.len().saturating_sub(LOG_KEEP_BYTES);
    if f.seek(SeekFrom::Start(skip)).is_err() {
        return;
    }
    let mut buf = Vec::with_capacity(LOG_KEEP_BYTES as usize);
    if f.read_to_end(&mut buf).is_err() || buf.is_empty() {
        return;
    }
    let start = buf.iter().position(|&b| b == b'\n').map_or(0, |i| i + 1);
    if let Ok(mut out) = OpenOptions::new().write(true).create(true).truncate(true).open(LOGFILE) {
        let _ = out.write_all(&buf[start..]);
    }
}

pub fn log_append(msg: &str) {
    log_roll();
    if let Ok(mut f) = OpenOptions::new().create(true).append(true).open(LOGFILE) {
        let _ = writeln!(f, "{}{}", local_timestamp(), msg);
    }
}

struct TraceInst {
    dir: String,
}

impl TraceInst {
    fn setup() -> Result<Self, String> {
        let dir = format!("{TRACE_ROOT}/instances/{INST_NAME}");
        let _ = fs::remove_dir(&dir);
        if let Err(e) = fs::create_dir(&dir) {
            if e.kind() != io::ErrorKind::AlreadyExists {
                return Err(format!("mkdir {dir}: {e}"));
            }
        }
        let inst = Self { dir };
        if let Err(e) = fs::write(format!("{}/buffer_size_kb", inst.dir), "4096") {
            eprintln!("warn: buffer_size_kb: {e}");
        }
        fs::write(format!("{}/events/filemap/{EVNAME}/enable", inst.dir), "1")
            .map_err(|e| format!("enable event: {e}"))?;
        fs::write(format!("{}/tracing_on", inst.dir), "1")
            .map_err(|e| format!("tracing_on: {e}"))?;
        Ok(inst)
    }

    fn pipe_path(&self) -> String {
        format!("{}/trace_pipe", self.dir)
    }
}

impl Drop for TraceInst {
    fn drop(&mut self) {
        let _ = fs::write(format!("{}/tracing_on", self.dir), "0");
        let _ = fs::write(format!("{}/events/filemap/{EVNAME}/enable", self.dir), "0");
        let _ = fs::remove_dir(&self.dir);
    }
}

fn cmd_record(args: &[String]) -> i32 {
    if args.is_empty() {
        eprintln!("usage: io_prefetch record <pkg> [duration_ms] [--profile-dir <d>] [--discard-weak] [--no-ebpf]");
        return 1;
    }
    let pkg = &args[0];
    let mut pdir = PROF_DIR.to_owned();
    let mut dur = LEARN_DURATION_MS;
    let mut discard_weak = false;
    let mut no_ebpf = false;

    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "--profile-dir" if i + 1 < args.len() => {
                i += 1;
                pdir = args[i].clone();
            }
            "--discard-weak" => discard_weak = true,
            "--no-ebpf" => no_ebpf = true,
            s if !s.starts_with('-') => {
                if let Ok(v) = s.parse::<u64>() {
                    dur = v;
                }
            }
            _ => {}
        }
        i += 1;
    }

    install_signal_handlers();

    let er = if !no_ebpf {
        match EbpfRec::open() {
            Ok(r) => Some(r),
            Err(e) => {
                eprintln!("ebpf record unavailable ({e}); falling back to tracefs");
                None
            }
        }
    } else {
        None
    };

    let (_inst, pipe_file) = if er.is_none() {
        let inst = match TraceInst::setup() {
            Ok(x) => x,
            Err(e) => {
                eprintln!("{e}");
                return 1;
            }
        };
        let f = match OpenOptions::new().read(true).custom_flags(O_NONBLOCK).open(inst.pipe_path()) {
            Ok(f) => f,
            Err(e) => {
                eprintln!("open {}: {e}", inst.pipe_path());
                return 1;
            }
        };
        (Some(inst), Some(f))
    } else {
        (None, None)
    };

    let mut evs: Vec<Ev> = Vec::with_capacity(4096);
    let mut scan = ScanState::default();
    let mut nproc = 0i32;
    let t0 = now_ms();
    scan.scan_pkg(pkg, &mut nproc, er.as_ref());
    let mut last_scan = now_ms();

    let mut rbuf = [0u8; 65536];
    let mut lbuf: Vec<u8> = Vec::with_capacity(16384);

    while !stop_requested() {
        if now_ms().saturating_sub(t0) >= dur {
            break;
        }
        if now_ms().saturating_sub(last_scan) >= SCAN_INTERVAL_MS {
            scan.scan_pkg(pkg, &mut nproc, er.as_ref());
            last_scan = now_ms();
        }
        if let Some(ref rec) = er {
            let mut p = PollFd { fd: rec.rb_fd(), events: POLLIN, revents: 0 };
            unsafe { poll(&mut p, 1, 50) };
            rec.drain(|re| {
                evs.push(Ev {
                    tid: re.tgid as i32,
                    maj: re.s_dev >> 20,
                    min: re.s_dev & 0xFFFFF,
                    ino: re.ino,
                    ofs: re.index << 12,
                    order: re.order as u32,
                    t_ms: now_ms(),
                });
            });
            continue;
        }
        if let Some(ref pf) = pipe_file {
            let mut p = PollFd { fd: pf.as_raw_fd(), events: POLLIN, revents: 0 };
            if unsafe { poll(&mut p, 1, 50) } <= 0 {
                continue;
            }
            let n = unsafe { read(pf.as_raw_fd(), rbuf.as_mut_ptr(), rbuf.len()) };
            if n <= 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == EAGAIN || err == EINTR {
                    continue;
                }
                break;
            }
            for &b in &rbuf[..n as usize] {
                if b == b'\n' {
                    if !lbuf.is_empty() {
                        if let Ok(line) = std::str::from_utf8(&lbuf) {
                            if let Some(ev) = parse_tracefs_event(line) {
                                evs.push(ev);
                            }
                        }
                        lbuf.clear();
                    }
                } else if lbuf.len() < 16383 {
                    lbuf.push(b);
                }
            }
        }
    }

    scan.scan_pkg(pkg, &mut nproc, er.as_ref());
    if let Some(ref rec) = er {
        rec.drain(|re| {
            evs.push(Ev {
                tid: re.tgid as i32,
                maj: re.s_dev >> 20,
                min: re.s_dev & 0xFFFFF,
                ino: re.ino,
                ofs: re.index << 12,
                order: re.order as u32,
                t_ms: now_ms(),
            });
        });
    }
    let mode = if er.is_some() { "ebpf" } else { "tracefs" };
    drop(er);
    drop(pipe_file);

    let events_total = evs.len();
    let sum = build_rec_fs(&evs, &scan);

    if discard_weak && (sum.total < LEARN_MIN_BYTES || sum.extents < LEARN_MIN_EXTENTS) {
        println!(
            "record pkg={pkg} events={events_total} kept={} files={} extents={} bytes={} ({:.2} MB) procs={nproc} discarded=weak mode={mode}",
            sum.kept, sum.files.len(), sum.extents, sum.total, sum.total as f64 / 1_048_576.0
        );
        return 0;
    }

    let np = rec_fs_to_prof(&sum.files);
    match profile_finalize(&pdir, pkg, np, &log_append) {
        Ok(runs) => {
            println!(
                "record pkg={pkg} events={events_total} kept={} files={} extents={} bytes={} ({:.2} MB) procs={nproc} cap64m={} mode={mode} runs={runs}",
                sum.kept,
                sum.files.len(),
                sum.extents,
                sum.total,
                sum.total as f64 / 1_048_576.0,
                if sum.total_bytes > MAX_PREFETCH_BYTES { "hit" } else { "no" }
            );
            0
        }
        Err(e) => {
            eprintln!("write {pdir}/{pkg}.prof: {e}");
            1
        }
    }
}

struct FdCache {
    entries: VecDeque<(String, File, u64)>,
}

impl FdCache {
    fn new() -> Self {
        Self { entries: VecDeque::with_capacity(FD_CACHE_MAX) }
    }

    fn get(&mut self, path: &str, nopens: &mut i32) -> Option<(i32, u64)> {
        if let Some((_, f, sz)) = self.entries.iter().find(|(p, _, _)| p == path) {
            return Some((f.as_raw_fd(), *sz));
        }
        let f = File::open(path).ok()?;
        *nopens += 1;
        let sz = f
            .metadata()
            .ok()
            .filter(|m| m.is_file())
            .map_or(u64::MAX, |m| m.size());
        if self.entries.len() == FD_CACHE_MAX {
            self.entries.pop_front();
        }
        let fd = f.as_raw_fd();
        self.entries.push_back((path.to_owned(), f, sz));
        Some((fd, sz))
    }
}

fn try_kernel_prefetch(extents: &[profile::Pext], budget: u64) -> Option<(u64, u64, usize)> {
    if !std::path::Path::new(KERNEL_PREFETCH_PROC).exists() {
        return None;
    }
    let mut queued = 0u64;
    let mut queued_bytes = 0u64;
    let mut unique: HashSet<&str> = HashSet::new();
    let mut chunk = String::with_capacity(32768);

    for ext in extents {
        if queued_bytes >= budget {
            break;
        }
        if !ext.path.starts_with('/') || ext.path.contains('\n') {
            continue;
        }
        let len = ext.len.min(budget - queued_bytes);
        let start_pg = ext.off >> 12;
        let nr_pg = (len + 4095) >> 12;
        if nr_pg == 0 {
            continue;
        }
        let line = format!("PREFETCH {start_pg} {nr_pg} {}\n", ext.path);
        if chunk.len() + line.len() > 60000 {
            fs::write(KERNEL_PREFETCH_PROC, &chunk).ok()?;
            chunk.clear();
        }
        chunk.push_str(&line);
        unique.insert(ext.path.as_str());
        queued += 1;
        queued_bytes += nr_pg << 12;
    }
    if !chunk.is_empty() {
        fs::write(KERNEL_PREFETCH_PROC, &chunk).ok()?;
    }
    Some((queued, queued_bytes, unique.len()))
}

fn cmd_replay(args: &[String]) -> i32 {
    if args.is_empty() {
        eprintln!("usage: io_prefetch replay <pkg> [--profile-dir <d>]");
        return 1;
    }
    let pkg = &args[0];
    let mut pdir = PROF_DIR.to_owned();
    let mut i = 1;
    while i < args.len() {
        if args[i] == "--profile-dir" && i + 1 < args.len() {
            i += 1;
            pdir = args[i].clone();
        }
        i += 1;
    }

    let prof_path = format!("{pdir}/{pkg}.prof");
    let pf = match prof_load_file(&prof_path) {
        Ok(p) => p,
        Err(e) => {
            eprintln!("no profile {prof_path}: {e}");
            return 1;
        }
    };
    if pf.extents.is_empty() {
        eprintln!("empty profile {prof_path}");
        return 1;
    }

    let total: u64 = pf.extents.iter().map(|e| e.len).sum();
    let unique_files: HashSet<&str> = pf.extents.iter().map(|e| e.path.as_str()).collect();
    let nup = unique_files.len();

    let (ps, psi_ok) = read_psi_state();
    let mut psimode = if psi_ok { "normal" } else { "unknown" };
    let mut budget = MAX_PREFETCH_BYTES;
    let psi_high = (ps.mem_ok && ps.mem10 >= 40.0) || (ps.avail_ok && ps.avail_mb < 1500);
    let psi_medium = (ps.mem_ok && ps.mem10 >= 15.0)
        || (ps.io_ok && ps.io10 >= 25.0)
        || (ps.avail_ok && ps.avail_mb < 2500);
    if psi_high {
        println!("replay skipped pkg={pkg} reason=psi_high");
        return 0;
    }
    if psi_medium {
        psimode = "medium";
        budget = 16 << 20;
    }

    let t0 = now_ms();
    if let Some((queued, queued_bytes, ntried)) = try_kernel_prefetch(&pf.extents, budget) {
        let el = now_ms().saturating_sub(t0);
        println!(
            "replay pkg={pkg} mode=kernel_ra files={ntried} unique_files={nup} extents={} bytes={total} ({:.2} MB) elapsed_ms={el} failed_sqe=0 open_fail=0 tried_unique={ntried} budget={budget} queued_extents={queued} queued_bytes={queued_bytes} psi={psimode}",
            pf.extents.len(),
            total as f64 / 1_048_576.0
        );
        if queued > 0 {
            touch_mtime(&prof_path);
        }
        return 0;
    }

    let mut ring = IoUring::setup(RING_ENTRIES).ok();
    let mode = if ring.is_some() { "io_uring" } else { "fallback" };

    let mut cache = FdCache::new();
    let mut nopens = 0i32;
    let mut failed = 0u64;
    let mut open_fail = 0u64;
    let mut batch: Vec<IpSqe> = Vec::with_capacity(SQ_BATCH);
    let mut queued = 0u64;
    let mut queued_bytes = 0u64;
    let mut tried: HashSet<&str> = HashSet::new();
    let mut failed_paths: HashSet<&str> = HashSet::new();

    for (idx, ext) in pf.extents.iter().enumerate() {
        if queued_bytes >= budget {
            break;
        }
        if failed_paths.contains(ext.path.as_str()) {
            continue;
        }
        tried.insert(ext.path.as_str());
        let Some((fd, sz)) = cache.get(&ext.path, &mut nopens) else {
            open_fail += 1;
            failed_paths.insert(ext.path.as_str());
            continue;
        };
        let off = ext.off;
        let mut len = ext.len;
        if sz != u64::MAX {
            if off >= sz {
                continue;
            }
            if off.saturating_add(len) > sz {
                len = sz - off;
            }
        }
        len = len.min(budget - queued_bytes);
        if let Some(ref mut r) = ring {
            batch.push(IoUring::make_fadvise_sqe(fd, off, len as u32, idx as u64));
            if batch.len() == SQ_BATCH {
                r.submit(&batch, &mut failed);
                batch.clear();
            }
        } else if !fadvise_or_readahead(fd, off, len) {
            failed += 1;
        }
        queued += 1;
        queued_bytes += len;
        if queued_bytes >= budget {
            break;
        }
    }
    if let Some(ref mut r) = ring {
        if !batch.is_empty() {
            r.submit(&batch, &mut failed);
        }
    }

    let el = now_ms().saturating_sub(t0);
    drop(cache);
    drop(ring);

    let ntried = tried.len();
    println!(
        "replay pkg={pkg} mode={mode} files={nopens} unique_files={nup} extents={} bytes={total} ({:.2} MB) elapsed_ms={el} failed_sqe={failed} open_fail={open_fail} tried_unique={ntried} budget={budget} queued_extents={queued} queued_bytes={queued_bytes} psi={psimode}",
        pf.extents.len(),
        total as f64 / 1_048_576.0
    );

    let stale = ntried >= 4 && open_fail * 2 > ntried as u64;
    if stale {
        match fs::remove_file(&prof_path) {
            Ok(()) => log_append(&format!("stale profile removed pkg={pkg} (open_fail={open_fail}/{ntried})")),
            Err(e) => log_append(&format!("stale profile unlink failed pkg={pkg}: {e}")),
        }
    } else if queued > 0 {
        touch_mtime(&prof_path);
    }
    0
}

fn cmd_confirm() -> i32 {
    let mut ring = match IoUring::setup(RING_ENTRIES) {
        Ok(r) => r,
        Err(e) => {
            println!("confirm mode=fallback io_uring_setup_failed={e}");
            return 1;
        }
    };
    let f = match File::open("/proc/self/exe") {
        Ok(f) => f,
        Err(e) => {
            println!("confirm mode=fallback open_failed={e}");
            return 1;
        }
    };
    let sqe = IoUring::make_fadvise_sqe(f.as_raw_fd(), 0, 4096, 1);
    let mut failed = 0u64;
    let t0 = now_ms();
    let rc = ring.submit(&[sqe], &mut failed);
    let el = now_ms().saturating_sub(t0);
    drop(f);
    drop(ring);

    let eb = EbpfTrigger::open();
    let rec = EbpfRec::open();
    let (_, psi_ok) = read_psi_state();
    let rec_s = if rec.is_ok() { "ok" } else { "fallback" };
    let psi_s = if psi_ok { "ok" } else { "fallback" };
    let kra_s = if std::path::Path::new(KERNEL_PREFETCH_PROC).exists() { "ok" } else { "absent" };

    match eb {
        Ok(t) => {
            println!(
                "confirm mode=io_uring ring_entries={RING_ENTRIES} sqe_rc={rc} failed={failed} elapsed_ms={el} ebpf=ok tp_id={} ebpf_trigger=ok ebpf_record={rec_s} kernel_prefetch={kra_s} psi={psi_s}",
                t.tp_id
            );
        }
        Err(ref e) => {
            println!(
                "confirm mode=io_uring ring_entries={RING_ENTRIES} sqe_rc={rc} failed={failed} elapsed_ms={el} ebpf=fallback reason={e} ebpf_trigger=fallback ebpf_record={rec_s} kernel_prefetch={kra_s} psi={psi_s}"
            );
        }
    }
    if let Err(ref e) = rec {
        eprintln!("confirm: ebpf record unavailable: {e}");
    }
    if rc == 0 && failed == 0 { 0 } else { 1 }
}

fn usage() {
    let _ = writeln!(
        io::stdout(),
        "io_prefetch v3 (Rust) - kernel ContPTE + eBPF self-learning cold-start I/O engine\n\
         usage:\n\
         \x20 io_prefetch record <pkg> [duration_ms] [--profile-dir <d>] [--discard-weak] [--no-ebpf]\n\
         \x20 io_prefetch replay <pkg> [--profile-dir <d>]\n\
         \x20 io_prefetch daemon [--profile-dir <d>] [--auto-learn] [--no-ebpf]\n\
         \x20 io_prefetch confirm\n\
         \x20 io_prefetch --help\n\
         record=filemap eBPF (fallback tracefs) + v2 profile fusion; replay=io_uring + PSI budget\n\
         daemon=task_rename eBPF trigger + {REC_SLOTS}x{PRE_CONFIRM_MS}ms pre-record slots + logcat confirm\n\
         auto-learn: uid>={LEARN_UID_MIN}, activity within {PRE_CONFIRM_MS} ms, no ':' in process name, {REC_SLOTS} slots,\n\
         \x20           {LEARN_DURATION_MS} ms capture, {LEARN_MAX_PROFILES} profiles LRU, discard under {} MiB or {LEARN_MIN_EXTENTS} extents\n\
         paths: profiles={PROF_DIR} log={LOGFILE}",
        LEARN_MIN_BYTES >> 20
    );
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 2 {
        usage();
        std::process::exit(1);
    }
    let code = match args[1].as_str() {
        "--help" | "-h" | "help" => {
            usage();
            0
        }
        "record" => cmd_record(&args[2..]),
        "replay" => cmd_replay(&args[2..]),
        "daemon" => cmd_daemon(&args[2..]),
        "confirm" => cmd_confirm(),
        _ => {
            usage();
            1
        }
    };
    std::process::exit(code);
}
