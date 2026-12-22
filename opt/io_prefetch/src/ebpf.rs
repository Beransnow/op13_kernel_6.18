use std::fs;
use std::io;
use std::mem::size_of;
use std::ptr;
use std::sync::atomic::{AtomicU32, AtomicUsize, Ordering};

use crate::sys::{
    close, ioctl, mmap, munmap, num_cpus, page_size, sys_bpf, sys_perf_event_open, BpfAttr,
    BpfInsn, PerfEventAttr, BPF_ANY, BPF_MAP_CREATE, BPF_MAP_DELETE_ELEM, BPF_MAP_TYPE_HASH,
    BPF_MAP_TYPE_RINGBUF, BPF_MAP_UPDATE_ELEM, BPF_PROG_LOAD, BPF_PROG_TYPE_TRACEPOINT,
    BPF_RB_FORCE_WAKEUP, MAP_FAILED, MAP_SHARED, PERF_EVENT_IOC_ENABLE, PERF_EVENT_IOC_SET_BPF,
    PERF_FLAG_FD_CLOEXEC, PROT_READ, PROT_WRITE,
};

pub const TRACE_ROOT: &str = "/sys/kernel/tracing";
pub const EVNAME: &str = "mm_filemap_add_to_page_cache";
pub const LEARN_UID_MIN: i32 = 10000;
pub const WATCH_TGID_MAX: u32 = 32;

const EBPF_RB_SIZE: usize = 64 << 10;
const EBPF_REC_RB_SIZE: usize = 256 << 10;
const EBPF_RB_HDR_SZ: usize = 8;
const EBPF_RB_BUSY_BIT: u32 = 1 << 31;
const EBPF_RB_DISCARD_BIT: u32 = 1 << 30;

// BPF instruction encoding constants
const BPF_LD: u8 = 0x00;
const BPF_LDX: u8 = 0x01;
const BPF_ST: u8 = 0x02;
const BPF_STX: u8 = 0x03;
const BPF_ALU: u8 = 0x04;
const BPF_JMP: u8 = 0x05;
const BPF_JMP32: u8 = 0x06;
const BPF_ALU64: u8 = 0x07;

const BPF_W: u8 = 0x00;
const BPF_B: u8 = 0x10;
const BPF_DW: u8 = 0x18;
const BPF_IMM: u8 = 0x00;
const BPF_MEM: u8 = 0x60;

const BPF_K: u8 = 0x00;
const BPF_X: u8 = 0x08;
const BPF_ADD: u8 = 0x00;
const BPF_RSH: u8 = 0x70;
const BPF_MOV: u8 = 0xb0;

const BPF_JA: u8 = 0x00;
const BPF_JEQ: u8 = 0x10;
const BPF_JNE: u8 = 0x50;
const BPF_JLT: u8 = 0xa0;
const BPF_CALL: u8 = 0x80;
const BPF_EXIT: u8 = 0x90;

const BPF_PSEUDO_MAP_FD: u8 = 1;
const BPF_FUNC_MAP_LOOKUP_ELEM: i32 = 1;
const BPF_FUNC_GET_CURRENT_PID_TGID: i32 = 14;
const BPF_FUNC_GET_CURRENT_UID_GID: i32 = 15;
const BPF_FUNC_RINGBUF_RESERVE: i32 = 131;
const BPF_FUNC_RINGBUF_SUBMIT: i32 = 132;

const fn mov64_reg(dst: u8, src: u8) -> BpfInsn { BpfInsn::raw(BPF_ALU64 | BPF_MOV | BPF_X, dst, src, 0, 0) }
const fn mov32_reg(dst: u8, src: u8) -> BpfInsn { BpfInsn::raw(BPF_ALU | BPF_MOV | BPF_X, dst, src, 0, 0) }
const fn mov64_imm(dst: u8, imm: i32) -> BpfInsn { BpfInsn::raw(BPF_ALU64 | BPF_MOV | BPF_K, dst, 0, 0, imm) }
const fn alu64_imm(op: u8, dst: u8, imm: i32) -> BpfInsn { BpfInsn::raw(BPF_ALU64 | op | BPF_K, dst, 0, 0, imm) }
const fn ldx_mem(sz: u8, dst: u8, src: u8, off: i16) -> BpfInsn { BpfInsn::raw(BPF_LDX | sz | BPF_MEM, dst, src, off, 0) }
const fn stx_mem(sz: u8, dst: u8, src: u8, off: i16) -> BpfInsn { BpfInsn::raw(BPF_STX | sz | BPF_MEM, dst, src, off, 0) }
const fn st_mem(sz: u8, dst: u8, off: i16, imm: i32) -> BpfInsn { BpfInsn::raw(BPF_ST | sz | BPF_MEM, dst, 0, off, imm) }
const fn jmp_imm(op: u8, dst: u8, imm: i32, off: i16) -> BpfInsn { BpfInsn::raw(BPF_JMP | op | BPF_K, dst, 0, off, imm) }
const fn jmp32_imm(op: u8, dst: u8, imm: i32, off: i16) -> BpfInsn { BpfInsn::raw(BPF_JMP32 | op | BPF_K, dst, 0, off, imm) }
const fn jmp_reg(op: u8, dst: u8, src: u8, off: i16) -> BpfInsn { BpfInsn::raw(BPF_JMP | op | BPF_X, dst, src, off, 0) }
const fn emit_call(func: i32) -> BpfInsn { BpfInsn::raw(BPF_JMP | BPF_CALL, 0, 0, 0, func) }
const fn exit_insn() -> BpfInsn { BpfInsn::raw(BPF_JMP | BPF_EXIT, 0, 0, 0, 0) }
const fn ld_map_fd_lo(dst: u8, fd: i32) -> BpfInsn { BpfInsn::raw(BPF_LD | BPF_DW | BPF_IMM, dst, BPF_PSEUDO_MAP_FD, 0, fd) }
const fn ld_map_fd_hi() -> BpfInsn { BpfInsn::raw(0, 0, 0, 0, 0) }

#[repr(C)]
#[derive(Clone, Copy)]
pub struct EbpfEv {
    pub pid: u32,
    pub uid: u32,
    pub comm: [u8; 16],
}

#[repr(C)]
#[derive(Clone, Copy)]
pub struct EbpfRecEv {
    pub tgid: u32,
    pub s_dev: u32,
    pub ino: u64,
    pub index: u64,
    pub order: u8,
    pub pad: [u8; 7],
}

const _: () = assert!(size_of::<EbpfEv>() == 24);
const _: () = assert!(size_of::<EbpfRecEv>() == 32);

struct RingBufMap {
    fd: i32,
    page_sz: usize,
    rb_size: usize,
    rb_mask: usize,
    cons_map: *mut u8,
    prod_map: *mut u8,
    cons_pos: *const AtomicUsize,
    prod_pos: *const AtomicUsize,
    data: *const u8,
}

impl RingBufMap {
    fn create(name: &[u8], rb_size: usize) -> Result<Self, String> {
        let page_sz = page_size();
        let mut attr = BpfAttr::zeroed();
        attr.put_u32(0, BPF_MAP_TYPE_RINGBUF);
        attr.put_u32(12, rb_size as u32);
        attr.put_name(28, name);
        let fd = sys_bpf(BPF_MAP_CREATE, &attr);
        if fd < 0 {
            return Err(format!("BPF_MAP_CREATE {}: {}", String::from_utf8_lossy(name), io::Error::last_os_error()));
        }
        let cons_map = unsafe { mmap(ptr::null_mut(), page_sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) };
        if cons_map == MAP_FAILED {
            let err = io::Error::last_os_error();
            unsafe { close(fd) };
            return Err(format!("mmap ringbuf cons: {err}"));
        }
        let prod_map = unsafe {
            mmap(ptr::null_mut(), page_sz + 2 * rb_size, PROT_READ, MAP_SHARED, fd, page_sz as i64)
        };
        if prod_map == MAP_FAILED {
            let err = io::Error::last_os_error();
            unsafe {
                munmap(cons_map, page_sz);
                close(fd);
            }
            return Err(format!("mmap ringbuf prod: {err}"));
        }
        Ok(Self {
            fd,
            page_sz,
            rb_size,
            rb_mask: rb_size - 1,
            cons_map,
            prod_map,
            cons_pos: cons_map as *const AtomicUsize,
            prod_pos: prod_map as *const AtomicUsize,
            data: unsafe { prod_map.add(page_sz) },
        })
    }

    fn drain<T: Copy>(&self, mut cb: impl FnMut(&T)) {
        unsafe {
            let prod = (*self.prod_pos).load(Ordering::Acquire);
            let mut cons = (*self.cons_pos).load(Ordering::Relaxed);
            while cons < prod {
                let lp = self.data.add(cons & self.rb_mask) as *const AtomicU32;
                let len = (*lp).load(Ordering::Acquire);
                if (len & EBPF_RB_BUSY_BIT) != 0 {
                    break;
                }
                let rec_len = (len & !(EBPF_RB_BUSY_BIT | EBPF_RB_DISCARD_BIT)) as usize;
                let data_off = (cons + EBPF_RB_HDR_SZ) & self.rb_mask;
                cons = cons.wrapping_add((rec_len + EBPF_RB_HDR_SZ + 7) & !7);
                if (len & EBPF_RB_DISCARD_BIT) == 0 && rec_len >= size_of::<T>() {
                    let ev = ptr::read_unaligned(self.data.add(data_off) as *const T);
                    cb(&ev);
                }
                (*self.cons_pos).store(cons, Ordering::Release);
            }
        }
    }
}

impl Drop for RingBufMap {
    fn drop(&mut self) {
        unsafe {
            if !self.prod_map.is_null() {
                munmap(self.prod_map, self.page_sz + 2 * self.rb_size);
            }
            if !self.cons_map.is_null() {
                munmap(self.cons_map, self.page_sz);
            }
            if self.fd >= 0 {
                close(self.fd);
            }
        }
    }
}

fn read_tp_id(path: &str) -> Result<i32, String> {
    let s = fs::read_to_string(path).map_err(|e| format!("{path}: {e}"))?;
    let id: i32 = s.trim().parse().map_err(|e| format!("{path}: {e}"))?;
    if id > 0 { Ok(id) } else { Err(format!("{path}: invalid id {id}")) }
}

fn load_tp_prog(name: &[u8], prog: &[BpfInsn], log_cap: usize) -> Result<i32, String> {
    let mut vlog = vec![0u8; log_cap];
    let license = b"GPL\0";
    let mut attr = BpfAttr::zeroed();
    attr.put_u32(0, BPF_PROG_TYPE_TRACEPOINT);
    attr.put_u32(4, prog.len() as u32);
    attr.put_u64(8, prog.as_ptr() as u64);
    attr.put_u64(16, license.as_ptr() as u64);
    attr.put_u32(24, 1);
    attr.put_u32(28, vlog.len() as u32);
    attr.put_u64(32, vlog.as_mut_ptr() as u64);
    attr.put_name(48, name);

    let fd = sys_bpf(BPF_PROG_LOAD, &attr);
    if fd < 0 {
        let err = io::Error::last_os_error();
        let end = vlog.iter().position(|&b| b == 0).unwrap_or(vlog.len());
        let tail_start = end.saturating_sub(3000);
        let tail = String::from_utf8_lossy(&vlog[tail_start..end]);
        return Err(format!("BPF_PROG_LOAD {}: {err} ({tail})", String::from_utf8_lossy(name)));
    }
    Ok(fd)
}

fn attach_tp(tp_id: i32, prog_fd: i32) -> Result<i32, String> {
    let pe = PerfEventAttr::tracepoint(tp_id);
    for c in 0..num_cpus() {
        let pfd = sys_perf_event_open(&pe, -1, c, -1, PERF_FLAG_FD_CLOEXEC);
        if pfd < 0 {
            continue;
        }
        let ok = unsafe {
            ioctl(pfd, PERF_EVENT_IOC_SET_BPF, prog_fd) >= 0
                && ioctl(pfd, PERF_EVENT_IOC_ENABLE, 0) >= 0
        };
        if ok {
            return Ok(pfd);
        }
        unsafe { close(pfd) };
    }
    Err(format!("perf_event attach failed: {}", io::Error::last_os_error()))
}

pub struct EbpfTrigger {
    rb: RingBufMap,
    prog_fd: i32,
    pe_fd: i32,
    pub tp_id: i32,
}

impl EbpfTrigger {
    pub fn open() -> Result<Self, String> {
        let tp_id = read_tp_id(&format!("{TRACE_ROOT}/events/task/task_rename/id"))
            .map_err(|e| format!("task_rename id unreadable: {e}"))?;
        let rb = RingBufMap::create(b"iopref_rb", EBPF_RB_SIZE)?;

        // Linux 6.18 arm64 task_rename ABI: oldcomm@12, newcomm@28
        let prog = [
            mov64_reg(6, 1),
            emit_call(BPF_FUNC_GET_CURRENT_UID_GID),
            mov32_reg(7, 0),
            jmp_imm(BPF_JLT, 7, LEARN_UID_MIN, 32),
            emit_call(BPF_FUNC_GET_CURRENT_PID_TGID),
            mov64_reg(8, 0),
            alu64_imm(BPF_RSH, 8, 32),
            mov32_reg(0, 0),
            jmp_reg(BPF_JNE, 8, 0, 27),
            ldx_mem(BPF_W, 1, 6, 12),
            jmp32_imm(BPF_JEQ, 1, 0x6f67_797a_u32 as i32, 4), // "zygo"
            jmp32_imm(BPF_JEQ, 1, 0x7061_7375_u32 as i32, 3), // "usap"
            jmp32_imm(BPF_JEQ, 1, 0x6e69_616d_u32 as i32, 2), // "main"
            jmp32_imm(BPF_JEQ, 1, 0x6572_703c_u32 as i32, 1), // "<pre"
            jmp_imm(BPF_JA, 0, 0, 21),
            ldx_mem(BPF_W, 2, 6, 28),
            jmp32_imm(BPF_JEQ, 2, 0x6572_703c_u32 as i32, 19),
            ld_map_fd_lo(1, rb.fd),
            ld_map_fd_hi(),
            mov64_imm(2, size_of::<EbpfEv>() as i32),
            mov64_imm(3, 0),
            emit_call(BPF_FUNC_RINGBUF_RESERVE),
            jmp_imm(BPF_JEQ, 0, 0, 13),
            stx_mem(BPF_W, 0, 8, 0),
            stx_mem(BPF_W, 0, 7, 4),
            ldx_mem(BPF_W, 1, 6, 28),
            stx_mem(BPF_W, 0, 1, 8),
            ldx_mem(BPF_W, 1, 6, 32),
            stx_mem(BPF_W, 0, 1, 12),
            ldx_mem(BPF_W, 1, 6, 36),
            stx_mem(BPF_W, 0, 1, 16),
            ldx_mem(BPF_W, 1, 6, 40),
            stx_mem(BPF_W, 0, 1, 20),
            mov64_reg(1, 0),
            mov64_imm(2, BPF_RB_FORCE_WAKEUP),
            emit_call(BPF_FUNC_RINGBUF_SUBMIT),
            mov64_imm(0, 0),
            exit_insn(),
        ];

        let prog_fd = load_tp_prog(b"iopref_rename", &prog, 4096)?;
        let pe_fd = match attach_tp(tp_id, prog_fd) {
            Ok(fd) => fd,
            Err(e) => {
                unsafe { close(prog_fd) };
                return Err(e);
            }
        };
        Ok(Self { rb, prog_fd, pe_fd, tp_id })
    }

    pub fn rb_fd(&self) -> i32 {
        self.rb.fd
    }

    pub fn drain(&self, cb: impl FnMut(&EbpfEv)) {
        self.rb.drain(cb);
    }
}

impl Drop for EbpfTrigger {
    fn drop(&mut self) {
        unsafe {
            if self.pe_fd >= 0 { close(self.pe_fd); }
            if self.prog_fd >= 0 { close(self.prog_fd); }
        }
    }
}

pub struct EbpfRec {
    watch_fd: i32,
    rb: RingBufMap,
    prog_fd: i32,
    pe_fd: i32,
}

impl EbpfRec {
    pub fn open() -> Result<Self, String> {
        let tp_id = read_tp_id(&format!("{TRACE_ROOT}/events/filemap/{EVNAME}/id"))
            .map_err(|e| format!("filemap tracepoint id unreadable: {e}"))?;

        let mut attr = BpfAttr::zeroed();
        attr.put_u32(0, BPF_MAP_TYPE_HASH);
        attr.put_u32(4, size_of::<u32>() as u32);
        attr.put_u32(8, size_of::<u32>() as u32);
        attr.put_u32(12, WATCH_TGID_MAX);
        attr.put_name(28, b"watch_tgid");
        let watch_fd = sys_bpf(BPF_MAP_CREATE, &attr);
        if watch_fd < 0 {
            return Err(format!("BPF_MAP_CREATE watch_tgid: {}", io::Error::last_os_error()));
        }

        let rb = match RingBufMap::create(b"rec_rb", EBPF_REC_RB_SIZE) {
            Ok(r) => r,
            Err(e) => {
                unsafe { close(watch_fd) };
                return Err(e);
            }
        };

        // filemap tracepoint ABI: i_ino@16, index@24, s_dev@32, order@36
        let prog = [
            mov64_reg(6, 1),
            emit_call(BPF_FUNC_GET_CURRENT_PID_TGID),
            mov64_reg(7, 0),
            alu64_imm(BPF_RSH, 7, 32),
            stx_mem(BPF_W, 10, 7, -4),
            mov64_reg(2, 10),
            alu64_imm(BPF_ADD, 2, -4),
            ld_map_fd_lo(1, watch_fd),
            ld_map_fd_hi(),
            emit_call(BPF_FUNC_MAP_LOOKUP_ELEM),
            jmp_imm(BPF_JEQ, 0, 0, 19),
            ld_map_fd_lo(1, rb.fd),
            ld_map_fd_hi(),
            mov64_imm(2, size_of::<EbpfRecEv>() as i32),
            mov64_imm(3, 0),
            emit_call(BPF_FUNC_RINGBUF_RESERVE),
            jmp_imm(BPF_JEQ, 0, 0, 13),
            st_mem(BPF_DW, 0, 24, 0),
            stx_mem(BPF_W, 0, 7, 0),
            ldx_mem(BPF_W, 1, 6, 32),
            stx_mem(BPF_W, 0, 1, 4),
            ldx_mem(BPF_DW, 1, 6, 16),
            stx_mem(BPF_DW, 0, 1, 8),
            ldx_mem(BPF_DW, 1, 6, 24),
            stx_mem(BPF_DW, 0, 1, 16),
            ldx_mem(BPF_B, 1, 6, 36),
            stx_mem(BPF_B, 0, 1, 24),
            mov64_reg(1, 0),
            mov64_imm(2, 0),
            emit_call(BPF_FUNC_RINGBUF_SUBMIT),
            mov64_imm(0, 0),
            exit_insn(),
        ];

        let prog_fd = match load_tp_prog(b"iopref_record", &prog, 8192) {
            Ok(fd) => fd,
            Err(e) => {
                unsafe { close(watch_fd) };
                return Err(e);
            }
        };
        let pe_fd = match attach_tp(tp_id, prog_fd) {
            Ok(fd) => fd,
            Err(e) => {
                unsafe {
                    close(prog_fd);
                    close(watch_fd);
                }
                return Err(e);
            }
        };
        Ok(Self { watch_fd, rb, prog_fd, pe_fd })
    }

    pub fn rb_fd(&self) -> i32 {
        self.rb.fd
    }

    pub fn watch(&self, tgid: u32, flags: u32) -> i32 {
        let mut attr = BpfAttr::zeroed();
        attr.put_u32(0, self.watch_fd as u32);
        attr.put_u64(8, &tgid as *const u32 as u64);
        attr.put_u64(16, &flags as *const u32 as u64);
        attr.put_u64(24, BPF_ANY);
        sys_bpf(BPF_MAP_UPDATE_ELEM, &attr)
    }

    pub fn unwatch(&self, tgid: u32) {
        let mut attr = BpfAttr::zeroed();
        attr.put_u32(0, self.watch_fd as u32);
        attr.put_u64(8, &tgid as *const u32 as u64);
        let _ = sys_bpf(BPF_MAP_DELETE_ELEM, &attr);
    }

    pub fn drain(&self, cb: impl FnMut(&EbpfRecEv)) {
        self.rb.drain(cb);
    }
}

impl Drop for EbpfRec {
    fn drop(&mut self) {
        unsafe {
            if self.pe_fd >= 0 { close(self.pe_fd); }
            if self.prog_fd >= 0 { close(self.prog_fd); }
            if self.watch_fd >= 0 { close(self.watch_fd); }
        }
    }
}
