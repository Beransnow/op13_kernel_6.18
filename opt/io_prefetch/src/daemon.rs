use std::collections::HashMap;
use std::fs::{self, OpenOptions};
use std::io;
use std::os::unix::io::AsRawFd;
use std::process::{Child, Command, Stdio};
use std::thread;
use std::time::Duration;

use crate::ebpf::{EbpfEv, EbpfRec, EbpfRecEv, EbpfTrigger, LEARN_UID_MIN};
use crate::log_append;
use crate::profile::{
    build_rec_fs, prof_exists, profile_finalize, profile_meta, rec_fs_to_prof, Ev, ScanState,
    LEARN_DURATION_MS, LEARN_MIN_BYTES, LEARN_MIN_EXTENTS, LOGFILE, PROF_DIR, SCAN_INTERVAL_MS,
};
use crate::sys::{
    epoch_sec, install_signal_handlers, kill, now_ms, pid_is_gone, poll, read, set_nonblock,
    stop_requested, PollFd, EAGAIN, EINTR, POLLERR, POLLHUP, POLLIN, SIGKILL, SIGTERM,
};

pub const COOLDOWN_MS: u64 = 10000;
pub const PRE_CONFIRM_MS: u64 = 2500;
pub const REC_SLOTS: usize = 8;
pub const SLOT_MAX_EVENTS: usize = 65536;
pub const REFINE_INTERVAL_S: u64 = 3600;

struct RecSlot {
    confirmed: bool,
    refine: bool,
    tgid: u32,
    proc: String,
    base: String,
    comm: String,
    end_ms: u64,
    confirm_deadline_ms: u64,
    last_scan_ms: u64,
    evs: Vec<Ev>,
    dropped: u64,
    overflow_logged: bool,
}

impl RecSlot {
    fn append_ev(&mut self, re: &EbpfRecEv) {
        if self.evs.len() >= SLOT_MAX_EVENTS {
            self.dropped += 1;
            if !self.overflow_logged {
                self.overflow_logged = true;
                log_append(&format!("preelearn overflow pid={} cap={SLOT_MAX_EVENTS}", self.tgid));
            }
            return;
        }
        self.evs.push(Ev {
            tid: re.tgid as i32,
            maj: re.s_dev >> 20,
            min: re.s_dev & 0xFFFFF,
            ino: re.ino,
            ofs: re.index << 12,
            order: re.order as u32,
            t_ms: now_ms(),
        });
    }
}

struct DaemonCtx {
    self_exe: String,
    pdir: String,
    auto_learn: bool,
    cooldowns: HashMap<String, u64>,
    kids: Vec<Child>,
    slots: [Option<RecSlot>; REC_SLOTS],
    scan: ScanState,
}

impl DaemonCtx {
    fn new(self_exe: String, pdir: String, auto_learn: bool) -> Self {
        Self {
            self_exe,
            pdir,
            auto_learn,
            cooldowns: HashMap::new(),
            kids: Vec::new(),
            slots: std::array::from_fn(|_| None),
            scan: ScanState::default(),
        }
    }

    fn reap_kids(&mut self) {
        self.kids.retain_mut(|c| !matches!(c.try_wait(), Ok(Some(_)) | Err(_)));
    }

    fn clear_if_idle(&mut self) {
        if self.slots.iter().all(Option::is_none) {
            self.scan.clear();
        }
    }

    fn slot_find_tgid(&self, tgid: u32) -> Option<usize> {
        self.slots.iter().position(|s| s.as_ref().is_some_and(|x| x.tgid == tgid))
    }

    fn slot_find_name(&self, proc_name: &str) -> Option<usize> {
        let mut exact: Option<usize> = None;
        let mut suffix: Option<usize> = None;
        let mut exact_amb = false;
        let mut suffix_amb = false;

        for (i, slot) in self.slots.iter().enumerate() {
            let Some(s) = slot.as_ref() else { continue };
            if s.confirmed || s.refine {
                continue;
            }
            if s.proc == proc_name || (!s.base.is_empty() && s.base == proc_name) {
                if exact.is_some() {
                    exact_amb = true;
                } else {
                    exact = Some(i);
                }
                continue;
            }
            // Only the original 15-byte comm may use suffix matching
            if s.comm.len() == 15 && proc_name.len() > 15 && proc_name.ends_with(&s.comm) {
                if suffix.is_some() {
                    suffix_amb = true;
                } else {
                    suffix = Some(i);
                }
            }
        }
        if exact_amb {
            return None;
        }
        if exact.is_some() {
            return exact;
        }
        if suffix_amb { None } else { suffix }
    }

    fn slot_start(
        &mut self,
        er: &EbpfRec,
        tgid: u32,
        proc_name: &str,
        base: &str,
        comm: &str,
        refine: bool,
        confirmed: bool,
        start_ms: u64,
    ) -> Option<usize> {
        if self.slot_find_tgid(tgid).is_some() {
            return None;
        }
        let idx = self.slots.iter().position(Option::is_none)?;
        self.scan.ts_add(tgid as i32);
        self.scan.scan_pid_paths(tgid as i32);
        if er.watch(tgid, if refine { 2 } else { 1 }) < 0 {
            log_append(&format!("watch_tgid add failed pid={tgid}: {}", io::Error::last_os_error()));
            self.clear_if_idle();
            return None;
        }
        if !refine {
            let _ = fs::write("/proc/coldstart_prefetch", format!("REC {tgid} 3500\n"));
        }
        self.slots[idx] = Some(RecSlot {
            confirmed,
            refine,
            tgid,
            proc: proc_name.to_owned(),
            base: base.to_owned(),
            comm: comm.to_owned(),
            end_ms: start_ms + LEARN_DURATION_MS,
            confirm_deadline_ms: start_ms + PRE_CONFIRM_MS,
            last_scan_ms: start_ms,
            evs: Vec::with_capacity(1024),
            dropped: 0,
            overflow_logged: false,
        });
        Some(idx)
    }

    fn slot_drop(&mut self, idx: usize, er: Option<&EbpfRec>, why: &str) {
        let Some(s) = self.slots[idx].take() else { return };
        if let Some(rec) = er {
            rec.unwatch(s.tgid);
        }
        let tag = if s.refine { "refine" } else { "preelearn" };
        let pkg = if !s.base.is_empty() { &s.base } else { &s.proc };
        log_append(&format!("{tag} drop pid={} pkg={pkg} reason={why}", s.tgid));
        drop(s);
        self.clear_if_idle();
    }

    fn slot_finalize(&mut self, idx: usize, er: Option<&EbpfRec>) {
        let Some(s) = self.slots[idx].take() else { return };
        let pkg = if !s.base.is_empty() { s.base.clone() } else { s.proc.clone() };
        let tag = if s.refine { "refine" } else { "preelearn" };
        if pkg.is_empty() {
            if let Some(rec) = er {
                rec.unwatch(s.tgid);
            }
            log_append(&format!("{tag} drop pid={} pkg= reason=no_pkg", s.tgid));
            self.clear_if_idle();
            return;
        }
        if let Some(rec) = er {
            rec.unwatch(s.tgid);
        }
        self.scan.scan_pid_paths(s.tgid as i32);
        let nev = s.evs.len();
        let sum = build_rec_fs(&s.evs, &self.scan);
        if sum.total < LEARN_MIN_BYTES || sum.extents < LEARN_MIN_EXTENTS {
            log_append(&format!(
                "{tag} discard weak pid={} pkg={pkg} events={nev} kept={} files={} extents={} bytes={} dropped={}",
                s.tgid, sum.kept, sum.files.len(), sum.extents, sum.total, s.dropped
            ));
            drop(s);
            self.clear_if_idle();
            return;
        }
        let np = rec_fs_to_prof(&sum.files);
        match profile_finalize(&self.pdir, &pkg, np, &log_append) {
            Ok(runs) => log_append(&format!(
                "{tag} write pid={} pkg={pkg} events={nev} kept={} files={} extents={} bytes={} runs={runs} dropped={}",
                s.tgid, sum.kept, sum.files.len(), sum.extents, sum.total, s.dropped
            )),
            Err(e) => log_append(&format!("{tag} write failed pid={} pkg={pkg}: {e}", s.tgid)),
        }
        drop(s);
        self.clear_if_idle();
    }

    fn trigger_replay(&mut self, src: &str, proc_name: &str, base: &str) {
        let now = now_ms();
        let last = self.cooldowns.entry(base.to_owned()).or_insert(0);
        if *last != 0 && now.saturating_sub(*last) < COOLDOWN_MS {
            *last = now;
            return;
        }
        *last = now;

        let mut cmd = Command::new(&self.self_exe);
        cmd.arg("replay").arg(base);
        if self.pdir != PROF_DIR {
            cmd.arg("--profile-dir").arg(&self.pdir);
        }
        if let Ok(f) = OpenOptions::new().create(true).append(true).open(LOGFILE) {
            if let Ok(f2) = f.try_clone() {
                cmd.stdout(Stdio::from(f)).stderr(Stdio::from(f2));
            }
        }
        let pid = match cmd.spawn() {
            Ok(child) => {
                let id = child.id() as i32;
                self.kids.push(child);
                id
            }
            Err(_) => -1,
        };
        log_append(&format!("{src} proc={proc_name} base={base} replay_pid={pid}"));
    }

    fn maybe_start_refine(&mut self, er: &EbpfRec, proc_name: &str, base: &str, tgid: u32) {
        let path = format!("{}/{base}.prof", self.pdir);
        let Some((runs, updated)) = profile_meta(&path) else { return };
        let now_s = epoch_sec();
        if runs >= 4 || now_s < updated || now_s - updated <= REFINE_INTERVAL_S {
            return;
        }
        if self.slot_find_tgid(tgid).is_some() {
            return;
        }
        if self.slot_start(er, tgid, proc_name, base, "", true, true, now_ms()).is_some() {
            log_append(&format!("refine start pid={tgid} base={base} runs={runs}"));
        } else {
            log_append(&format!("refine skipped pid={tgid} base={base} slots full"));
        }
    }

    fn maybe_start_learn(&mut self, er: &EbpfRec, ev: &EbpfEv) {
        if (ev.uid as i32) < LEARN_UID_MIN {
            return;
        }
        let comm = cstr_bytes(&ev.comm);
        if comm.contains(':') || self.slot_find_tgid(ev.pid).is_some() {
            return;
        }
        let proc_name = read_proc_cmdline(ev.pid).unwrap_or_else(|| comm.clone());
        if proc_name.contains(':') {
            return;
        }
        if self.slot_start(er, ev.pid, &proc_name, &proc_name, &comm, false, false, now_ms()).is_some() {
            log_append(&format!("preelearn start pid={} proc={proc_name}", ev.pid));
        } else {
            log_append(&format!("preelearn skipped pid={} proc={proc_name} slots full", ev.pid));
        }
    }

    fn handle_trigger_ev(&mut self, ev: &EbpfEv, er: Option<&EbpfRec>) {
        if let Some((base, proc_name)) = ebpf_match_profile(&self.pdir, ev) {
            self.trigger_replay("ebpf_rename", &proc_name, &base);
            if self.auto_learn {
                if let Some(rec) = er {
                    self.maybe_start_refine(rec, &proc_name, &base, ev.pid);
                }
            }
        } else if self.auto_learn {
            if let Some(rec) = er {
                self.maybe_start_learn(rec, ev);
            }
        }
    }

    fn handle_logcat_line(&mut self, line: &str, er: Option<&EbpfRec>) {
        let Some(pos) = line.find("am_proc_start") else { return };
        let rest = &line[pos..];
        let (Some(lb), Some(rb)) = (rest.find('['), rest.rfind(']')) else { return };
        if rb <= lb {
            return;
        }
        let toks: Vec<&str> = rest[lb + 1..rb].split(',').take(8).collect();
        if toks.len() < 4 {
            return;
        }
        let proc_name = toks[3];
        if proc_name.is_empty() {
            return;
        }
        let Ok(pid) = toks[1].trim().parse::<i32>() else { return };
        let Ok(uid) = toks[2].trim().parse::<i64>() else { return };

        if let Some(base) = prof_exists(&self.pdir, proc_name) {
            self.trigger_replay("am_proc_start", proc_name, &base);
            return;
        }
        if !self.auto_learn || toks.len() < 5 {
            return;
        }
        let htype = toks[4];
        let found = self
            .slot_find_tgid(pid as u32)
            .or_else(|| self.slot_find_name(proc_name));

        if let Some(idx) = found {
            let (is_done, old_tgid) = {
                let s = self.slots[idx].as_ref().unwrap();
                (s.refine || s.confirmed, s.tgid)
            };
            if is_done {
                return;
            }
            if let Some(s) = self.slots[idx].as_mut() {
                s.proc = proc_name.to_owned();
                s.base = proc_name.to_owned();
            }
            if uid >= LEARN_UID_MIN as i64 && !proc_name.contains(':') && htype.contains("activity") {
                if old_tgid != pid as u32 {
                    let Some(rec) = er else {
                        log_append(&format!(
                            "preelearn rekey failed old_pid={old_tgid} pid={pid} pkg={proc_name}: no rec engine"
                        ));
                        self.slots[idx] = None;
                        self.clear_if_idle();
                        return;
                    };
                    self.slot_drop(idx, Some(rec), "rekey");
                    if self
                        .slot_start(rec, pid as u32, proc_name, proc_name, "", false, true, now_ms())
                        .is_none()
                    {
                        log_append(&format!("preelearn rekey failed old_pid={old_tgid} pid={pid} pkg={proc_name}"));
                        return;
                    }
                    log_append(&format!("preelearn rekey old_pid={old_tgid} pid={pid} pkg={proc_name}"));
                } else if let Some(s) = self.slots[idx].as_mut() {
                    s.confirmed = true;
                }
                log_append(&format!("preelearn confirm pid={pid} pkg={proc_name} uid={uid} hosting={htype}"));
            } else {
                let why = if !htype.contains("activity") {
                    "no_activity"
                } else if proc_name.contains(':') {
                    "subproc"
                } else {
                    "uid"
                };
                self.slot_drop(idx, er, why);
            }
            return;
        }

        if let Some(rec) = er {
            if uid >= LEARN_UID_MIN as i64 && !proc_name.contains(':') && htype.contains("activity") {
                if self
                    .slot_start(rec, pid as u32, proc_name, proc_name, "", false, true, now_ms())
                    .is_some()
                {
                    log_append(&format!("preelearn late-start pid={pid} pkg={proc_name} uid={uid} hosting={htype}"));
                } else {
                    log_append(&format!("preelearn late-start skipped pid={pid} pkg={proc_name} slots full"));
                }
            }
        }
    }
}

fn cstr_bytes(buf: &[u8]) -> String {
    let end = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
    String::from_utf8_lossy(&buf[..end]).into_owned()
}

fn read_proc_cmdline(pid: u32) -> Option<String> {
    let bytes = fs::read(format!("/proc/{pid}/cmdline")).ok()?;
    let end = bytes.iter().position(|&b| b == 0).unwrap_or(bytes.len());
    let s = std::str::from_utf8(&bytes[..end]).ok()?;
    if s.is_empty()
        || s.starts_with("zygote")
        || s.starts_with("usap")
        || s == "main"
        || s.starts_with("<pre")
    {
        return None;
    }
    Some(s.to_owned())
}

fn ebpf_match_profile(dir: &str, ev: &EbpfEv) -> Option<(String, String)> {
    if let Some(cmd) = read_proc_cmdline(ev.pid) {
        if let Some(base) = prof_exists(dir, &cmd) {
            return Some((base, cmd));
        }
    }
    let comm = cstr_bytes(&ev.comm);
    if comm.len() < 4 {
        return None;
    }
    if let Some(base) = prof_exists(dir, &comm) {
        return Some((base, comm));
    }
    let rd = fs::read_dir(dir).ok()?;
    for ent in rd.flatten() {
        let fname = ent.file_name();
        let Some(ns) = fname.to_str() else { continue };
        let Some(pkg) = ns.strip_suffix(".prof") else { continue };
        if pkg.len() >= comm.len() && (pkg.ends_with(&comm) || pkg.starts_with(&comm)) {
            return Some((pkg.to_owned(), comm));
        }
    }
    None
}

struct LogcatProc {
    child: Child,
    fd: i32,
}

impl LogcatProc {
    fn start() -> io::Result<Self> {
        let child = Command::new("/system/bin/logcat")
            .args(["-b", "events", "-T", "1", "-v", "brief"])
            .stdout(Stdio::piped())
            .spawn()?;
        let fd = child.stdout.as_ref().unwrap().as_raw_fd();
        set_nonblock(fd);
        Ok(Self { child, fd })
    }

    fn stop(mut self) {
        let pid = self.child.id() as i32;
        drop(self.child.stdout.take());
        unsafe { kill(pid, SIGTERM) };
        for _ in 0..20 {
            if matches!(self.child.try_wait(), Ok(Some(_)) | Err(_)) {
                return;
            }
            thread::sleep(Duration::from_millis(10));
        }
        unsafe { kill(pid, SIGKILL) };
        let _ = self.child.wait();
    }
}

pub fn cmd_daemon(args: &[String]) -> i32 {
    let mut pdir = PROF_DIR.to_owned();
    let mut auto_learn = false;
    let mut use_ebpf = true;

    let mut i = 0;
    while i < args.len() {
        match args[i].as_str() {
            "--profile-dir" if i + 1 < args.len() => {
                i += 1;
                pdir = args[i].clone();
            }
            "--auto-learn" => auto_learn = true,
            "--no-ebpf" => use_ebpf = false,
            _ => {}
        }
        i += 1;
    }

    install_signal_handlers();

    let self_exe = match fs::read_link("/proc/self/exe") {
        Ok(p) => p.to_string_lossy().into_owned(),
        Err(e) => {
            eprintln!("readlink /proc/self/exe: {e}");
            return 1;
        }
    };

    let eb = if use_ebpf {
        match EbpfTrigger::open() {
            Ok(t) => Some(t),
            Err(e) => {
                log_append(&format!("ebpf trigger fallback to logcat: {e}"));
                None
            }
        }
    } else {
        None
    };

    let er = if use_ebpf {
        match EbpfRec::open() {
            Ok(r) => Some(r),
            Err(e) => {
                log_append(&format!("ebpf record unavailable: {e}"));
                None
            }
        }
    } else {
        None
    };

    let mut next_logcat_ms = 0u64;
    let mut logcat = match LogcatProc::start() {
        Ok(lc) => Some(lc),
        Err(e) => {
            log_append(&format!("logcat start failed: {e}"));
            next_logcat_ms = now_ms() + 5000;
            None
        }
    };

    let mut ctx = DaemonCtx::new(self_exe, pdir.clone(), auto_learn);
    let mut lbuf: Vec<u8> = Vec::with_capacity(8192);
    let mut tmp_read = [0u8; 4096];

    log_append(&format!(
        "daemon start profile_dir={pdir} auto_learn={} ebpf_trigger={} ebpf_record={} v2=1",
        auto_learn as i32,
        eb.is_some() as i32,
        er.is_some() as i32
    ));

    while !stop_requested() {
        ctx.reap_kids();
        let nowm = now_ms();
        if logcat.is_none() && nowm >= next_logcat_ms {
            match LogcatProc::start() {
                Ok(lc) => {
                    log_append(&format!("logcat restarted pid={}", lc.child.id()));
                    logcat = Some(lc);
                    next_logcat_ms = 0;
                }
                Err(e) => {
                    next_logcat_ms = nowm + 5000;
                    log_append(&format!("logcat restart failed: {e}"));
                }
            }
        }

        let mut pfds = [PollFd::default(); 3];
        let mut nfds = 0usize;
        let mut idx_eb = None;
        let mut idx_rec = None;
        let mut idx_log = None;

        if let Some(ref t) = eb {
            idx_eb = Some(nfds);
            pfds[nfds] = PollFd { fd: t.rb_fd(), events: POLLIN, revents: 0 };
            nfds += 1;
        }
        if let Some(ref r) = er {
            idx_rec = Some(nfds);
            pfds[nfds] = PollFd { fd: r.rb_fd(), events: POLLIN, revents: 0 };
            nfds += 1;
        }
        if let Some(ref lc) = logcat {
            idx_log = Some(nfds);
            pfds[nfds] = PollFd { fd: lc.fd, events: POLLIN, revents: 0 };
            nfds += 1;
        }

        let pr = unsafe { poll(pfds.as_mut_ptr(), nfds, 100) };
        if pr < 0 && io::Error::last_os_error().raw_os_error() != Some(EINTR) {
            break;
        }

        if let (Some(i), Some(ref t)) = (idx_eb, &eb) {
            if (pfds[i].revents & POLLIN) != 0 {
                t.drain(|ev| ctx.handle_trigger_ev(ev, er.as_ref()));
            }
        }
        if let (Some(i), Some(ref r)) = (idx_rec, &er) {
            if (pfds[i].revents & POLLIN) != 0 {
                r.drain(|re| {
                    for s in ctx.slots.iter_mut().flatten() {
                        if s.tgid == re.tgid {
                            s.append_ev(re);
                            break;
                        }
                    }
                });
            }
        }
        if let Some(i) = idx_log {
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0 {
                let mut dead = false;
                if let Some(ref lc) = logcat {
                    loop {
                        let n = unsafe { read(lc.fd, tmp_read.as_mut_ptr(), tmp_read.len()) };
                        if n > 0 {
                            lbuf.extend_from_slice(&tmp_read[..n as usize]);
                            while let Some(pos) = lbuf.iter().position(|&b| b == b'\n') {
                                let line = String::from_utf8_lossy(&lbuf[..pos]).into_owned();
                                lbuf.drain(..=pos);
                                ctx.handle_logcat_line(&line, er.as_ref());
                            }
                            if lbuf.len() > 8192 {
                                lbuf.clear();
                            }
                        } else if n == 0 {
                            dead = true;
                            break;
                        } else {
                            let e = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                            if e == EAGAIN || e == EINTR {
                                break;
                            }
                            dead = true;
                            break;
                        }
                    }
                }
                if dead {
                    if let Some(lc) = logcat.take() {
                        lc.stop();
                    }
                    lbuf.clear();
                    next_logcat_ms = now_ms() + 5000;
                }
            }
        }

        let nowm = now_ms();
        for idx in 0..REC_SLOTS {
            let Some((tgid, confirmed, refine, deadline, end_ms, last_scan)) =
                ctx.slots[idx].as_ref().map(|s| {
                    (s.tgid, s.confirmed, s.refine, s.confirm_deadline_ms, s.end_ms, s.last_scan_ms)
                })
            else {
                continue;
            };
            if pid_is_gone(tgid) {
                if confirmed || refine {
                    ctx.slot_finalize(idx, er.as_ref());
                } else {
                    ctx.slot_drop(idx, er.as_ref(), "exit");
                }
                continue;
            }
            if !confirmed && nowm >= deadline {
                ctx.slot_drop(idx, er.as_ref(), "confirm_timeout");
                continue;
            }
            if nowm >= end_ms {
                if confirmed || refine {
                    ctx.slot_finalize(idx, er.as_ref());
                } else {
                    ctx.slot_drop(idx, er.as_ref(), "timeout");
                }
                continue;
            }
            if nowm.saturating_sub(last_scan) >= SCAN_INTERVAL_MS {
                ctx.scan.scan_pid_paths(tgid as i32);
                if let Some(s) = ctx.slots[idx].as_mut() {
                    s.last_scan_ms = nowm;
                }
            }
        }
    }

    for idx in 0..REC_SLOTS {
        if let Some(s) = ctx.slots[idx].take() {
            if let Some(ref r) = er {
                r.unwatch(s.tgid);
            }
        }
    }
    drop(er);
    drop(eb);
    if let Some(lc) = logcat.take() {
        lc.stop();
    }
    ctx.reap_kids();
    log_append("daemon stop");
    0
}
