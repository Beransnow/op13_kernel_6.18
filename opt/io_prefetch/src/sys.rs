#![allow(dead_code)]

use std::ffi::CString;
use std::io;
use std::mem::size_of;
use std::ptr;
use std::sync::atomic::{AtomicBool, Ordering};

pub const O_RDONLY: i32 = 0;
pub const O_NONBLOCK: i32 = 0x800;
pub const O_CLOEXEC: i32 = 0x80000;
pub const F_GETFL: i32 = 3;
pub const F_SETFL: i32 = 4;

pub const PROT_READ: i32 = 1;
pub const PROT_WRITE: i32 = 2;
pub const MAP_SHARED: i32 = 0x01;
pub const MAP_POPULATE: i32 = 0x8000;
pub const MAP_FAILED: *mut u8 = usize::MAX as *mut u8;

pub const POSIX_FADV_WILLNEED: i32 = 3;
pub const AT_FDCWD: i32 = -100;

pub const POLLIN: i16 = 0x001;
pub const POLLERR: i16 = 0x008;
pub const POLLHUP: i16 = 0x010;

pub const SIGHUP: i32 = 1;
pub const SIGINT: i32 = 2;
pub const SIGKILL: i32 = 9;
pub const SIGTERM: i32 = 15;

pub const ESRCH: i32 = 3;
pub const EINTR: i32 = 4;
pub const EAGAIN: i32 = 11;

pub const CLOCK_MONOTONIC: i32 = 1;
pub const SC_PAGESIZE: i32 = 30;
pub const SC_NPROCESSORS_CONF: i32 = 83;

pub const PERF_TYPE_TRACEPOINT: u32 = 2;
pub const PERF_FLAG_FD_CLOEXEC: usize = 8;
pub const PERF_EVENT_IOC_ENABLE: usize = 0x2400;
pub const PERF_EVENT_IOC_SET_BPF: usize = 0x4004_2408;

pub const BPF_MAP_CREATE: i32 = 0;
pub const BPF_MAP_UPDATE_ELEM: i32 = 2;
pub const BPF_MAP_DELETE_ELEM: i32 = 3;
pub const BPF_PROG_LOAD: i32 = 5;

pub const BPF_MAP_TYPE_HASH: u32 = 1;
pub const BPF_MAP_TYPE_RINGBUF: u32 = 27;
pub const BPF_PROG_TYPE_TRACEPOINT: u32 = 5;
pub const BPF_ANY: u64 = 0;
pub const BPF_RB_FORCE_WAKEUP: i32 = 2;

pub const SYS_IO_URING_SETUP: isize = 425;
pub const SYS_IO_URING_ENTER: isize = 426;

#[cfg(target_arch = "aarch64")]
pub const SYS_BPF: isize = 280;
#[cfg(target_arch = "aarch64")]
pub const SYS_PERF_EVENT_OPEN: isize = 241;

#[cfg(target_arch = "x86_64")]
pub const SYS_BPF: isize = 321;
#[cfg(target_arch = "x86_64")]
pub const SYS_PERF_EVENT_OPEN: isize = 298;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct Timespec {
    pub tv_sec: i64,
    pub tv_nsec: i64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct PollFd {
    pub fd: i32,
    pub events: i16,
    pub revents: i16,
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct Tm {
    pub tm_sec: i32,
    pub tm_min: i32,
    pub tm_hour: i32,
    pub tm_mday: i32,
    pub tm_mon: i32,
    pub tm_year: i32,
    pub tm_wday: i32,
    pub tm_yday: i32,
    pub tm_isdst: i32,
    pub _pad: [u8; 20],
}

const _: () = assert!(size_of::<Tm>() == 56);

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct BpfInsn {
    pub code: u8,
    pub regs: u8,
    pub off: i16,
    pub imm: i32,
}

const _: () = assert!(size_of::<BpfInsn>() == 8);

impl BpfInsn {
    pub const fn raw(code: u8, dst: u8, src: u8, off: i16, imm: i32) -> Self {
        Self { code, regs: (dst & 0xf) | ((src & 0xf) << 4), off, imm }
    }
}

#[repr(C, align(8))]
pub struct BpfAttr {
    pub buf: [u8; 168],
}

impl BpfAttr {
    pub fn zeroed() -> Self {
        Self { buf: [0u8; 168] }
    }
    pub fn put_u32(&mut self, off: usize, v: u32) {
        self.buf[off..off + 4].copy_from_slice(&v.to_ne_bytes());
    }
    pub fn put_u64(&mut self, off: usize, v: u64) {
        self.buf[off..off + 8].copy_from_slice(&v.to_ne_bytes());
    }
    pub fn put_name(&mut self, off: usize, s: &[u8]) {
        let n = s.len().min(15);
        self.buf[off..off + n].copy_from_slice(&s[..n]);
    }
}

#[repr(C, align(8))]
pub struct PerfEventAttr {
    pub buf: [u8; 144],
}

impl PerfEventAttr {
    pub fn tracepoint(tp_id: i32) -> Self {
        let mut a = Self { buf: [0u8; 144] };
        a.buf[0..4].copy_from_slice(&PERF_TYPE_TRACEPOINT.to_ne_bytes());
        a.buf[4..8].copy_from_slice(&(144u32).to_ne_bytes());
        a.buf[8..16].copy_from_slice(&(tp_id as u64).to_ne_bytes());
        a.buf[16..24].copy_from_slice(&1u64.to_ne_bytes());
        a.buf[48..52].copy_from_slice(&1u32.to_ne_bytes());
        a
    }
}

extern "C" {
    pub fn syscall(num: isize, ...) -> isize;
    pub fn mmap(addr: *mut u8, len: usize, prot: i32, flags: i32, fd: i32, off: i64) -> *mut u8;
    pub fn munmap(addr: *mut u8, len: usize) -> i32;
    pub fn close(fd: i32) -> i32;
    pub fn ioctl(fd: i32, req: usize, ...) -> i32;
    pub fn fcntl(fd: i32, cmd: i32, ...) -> i32;
    pub fn poll(fds: *mut PollFd, nfds: usize, timeout: i32) -> i32;
    pub fn kill(pid: i32, sig: i32) -> i32;
    pub fn posix_fadvise(fd: i32, off: i64, len: i64, advice: i32) -> i32;
    pub fn readahead(fd: i32, off: i64, count: usize) -> isize;
    pub fn utimensat(dirfd: i32, path: *const u8, times: *const Timespec, flags: i32) -> i32;
    pub fn sysconf(name: i32) -> isize;
    pub fn clock_gettime(clk_id: i32, tp: *mut Timespec) -> i32;
    pub fn time(t: *mut i64) -> i64;
    pub fn localtime_r(timep: *const i64, res: *mut Tm) -> *mut Tm;
    pub fn signal(sig: i32, handler: extern "C" fn(i32)) -> usize;
    pub fn read(fd: i32, buf: *mut u8, count: usize) -> isize;
}

static STOP: AtomicBool = AtomicBool::new(false);

extern "C" fn on_sig(_s: i32) {
    STOP.store(true, Ordering::Relaxed);
}

pub fn install_signal_handlers() {
    unsafe {
        signal(SIGINT, on_sig);
        signal(SIGTERM, on_sig);
        signal(SIGHUP, on_sig);
    }
}

pub fn stop_requested() -> bool {
    STOP.load(Ordering::Relaxed)
}

pub fn now_ms() -> u64 {
    let mut ts = Timespec::default();
    unsafe { clock_gettime(CLOCK_MONOTONIC, &mut ts) };
    (ts.tv_sec as u64)
        .saturating_mul(1000)
        .saturating_add((ts.tv_nsec as u64) / 1_000_000)
}

pub fn epoch_sec() -> u64 {
    let t = unsafe { time(ptr::null_mut()) };
    if t < 0 { 0 } else { t as u64 }
}

pub fn local_timestamp() -> String {
    let t = unsafe { time(ptr::null_mut()) };
    let mut tm = Tm {
        tm_sec: 0, tm_min: 0, tm_hour: 0, tm_mday: 0, tm_mon: 0,
        tm_year: 0, tm_wday: 0, tm_yday: 0, tm_isdst: 0, _pad: [0; 20],
    };
    unsafe { localtime_r(&t, &mut tm) };
    format!(
        "[{:02}-{:02} {:02}:{:02}:{:02}] ",
        tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec
    )
}

pub fn page_size() -> usize {
    let v = unsafe { sysconf(SC_PAGESIZE) };
    if v > 0 { v as usize } else { 4096 }
}

pub fn num_cpus() -> i32 {
    let n = unsafe { sysconf(SC_NPROCESSORS_CONF) };
    if n <= 0 { 8 } else if n > 64 { 64 } else { n as i32 }
}

pub fn dev_major(dev: u64) -> u32 {
    (((dev >> 8) & 0xfff) | ((dev >> 32) & !0xfff)) as u32
}

pub fn dev_minor(dev: u64) -> u32 {
    ((dev & 0xff) | ((dev >> 12) & !0xff)) as u32
}

pub fn sys_bpf(cmd: i32, attr: &BpfAttr) -> i32 {
    unsafe { syscall(SYS_BPF, cmd, attr as *const BpfAttr, size_of::<BpfAttr>() as u32) as i32 }
}

pub fn sys_perf_event_open(attr: &PerfEventAttr, pid: i32, cpu: i32, group_fd: i32, flags: usize) -> i32 {
    unsafe { syscall(SYS_PERF_EVENT_OPEN, attr as *const PerfEventAttr, pid, cpu, group_fd, flags) as i32 }
}

pub fn set_nonblock(fd: i32) {
    unsafe {
        let fl = fcntl(fd, F_GETFL);
        if fl >= 0 {
            fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        }
    }
}

pub fn touch_mtime(path: &str) {
    if let Ok(c) = CString::new(path) {
        unsafe {
            utimensat(AT_FDCWD, c.as_ptr() as *const u8, ptr::null(), 0);
        }
    }
}

pub fn pid_is_gone(pid: u32) -> bool {
    let rc = unsafe { kill(pid as i32, 0) };
    rc < 0 && io::Error::last_os_error().raw_os_error() == Some(ESRCH)
}

pub fn fadvise_or_readahead(fd: i32, off: u64, len: u64) -> bool {
    let rc = unsafe { posix_fadvise(fd, off as i64, len as i64, POSIX_FADV_WILLNEED) };
    if rc == 0 {
        return true;
    }
    unsafe { readahead(fd, off as i64, len as usize) >= 0 }
}
