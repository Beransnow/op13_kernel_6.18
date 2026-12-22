use std::io;
use std::mem::size_of;
use std::ptr;
use std::sync::atomic::{AtomicU32, Ordering};

use crate::sys::{
    self, close, mmap, munmap, syscall, MAP_FAILED, MAP_POPULATE, MAP_SHARED, PROT_READ,
    PROT_WRITE, SYS_IO_URING_ENTER, SYS_IO_URING_SETUP,
};

pub const IP_OP_FADVISE: u8 = 24;
pub const IP_ENTER_GETEVENTS: u32 = 1;
const IP_OFF_SQ_RING: i64 = 0;
const IP_OFF_CQ_RING: i64 = 0x800_0000;
const IP_OFF_SQES: i64 = 0x1000_0000;

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct IpSqe {
    pub opcode: u8,
    pub flags: u8,
    pub ioprio: u16,
    pub fd: i32,
    pub off: u64,
    pub addr: u64,
    pub len: u32,
    pub op_flags: u32,
    pub user_data: u64,
    pub buf_index: u16,
    pub personality: u16,
    pub splice_fd_in: i32,
    pub addr3: u64,
    pub pad: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct IpCqe {
    pub user_data: u64,
    pub res: i32,
    pub flags: u32,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct IpSqOff {
    pub head: u32,
    pub tail: u32,
    pub ring_mask: u32,
    pub ring_entries: u32,
    pub flags: u32,
    pub dropped: u32,
    pub array: u32,
    pub resv1: u32,
    pub user_addr: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct IpCqOff {
    pub head: u32,
    pub tail: u32,
    pub ring_mask: u32,
    pub ring_entries: u32,
    pub overflow: u32,
    pub cqes: u32,
    pub flags: u32,
    pub resv1: u32,
    pub user_addr: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Default)]
pub struct IpParams {
    pub sq_entries: u32,
    pub cq_entries: u32,
    pub flags: u32,
    pub sq_thread_cpu: u32,
    pub sq_thread_idle: u32,
    pub features: u32,
    pub wq_fd: u32,
    pub resv: [u32; 3],
    pub sq_off: IpSqOff,
    pub cq_off: IpCqOff,
}

const _: () = assert!(size_of::<IpSqe>() == 64);
const _: () = assert!(size_of::<IpCqe>() == 16);
const _: () = assert!(size_of::<IpParams>() == 120);

pub struct IoUring {
    fd: i32,
    sq_base: *mut u8,
    cq_base: *mut u8,
    sqe_base: *mut u8,
    sq_sz: usize,
    cq_sz: usize,
    sqe_sz: usize,
    sq_tail: *const AtomicU32,
    sq_mask: u32,
    sq_array: *mut u32,
    cq_head: *const AtomicU32,
    cq_tail: *const AtomicU32,
    cq_mask: u32,
    sqes: *mut IpSqe,
    cqes: *const IpCqe,
}

impl IoUring {
    pub fn setup(entries: u32) -> io::Result<Self> {
        let mut p = IpParams::default();
        let fd = unsafe { syscall(SYS_IO_URING_SETUP, entries, &mut p as *mut IpParams) as i32 };
        if fd < 0 {
            return Err(io::Error::last_os_error());
        }

        let sq_sz = p.sq_off.array as usize + p.sq_entries as usize * size_of::<u32>();
        let cq_sz = p.cq_off.cqes as usize + p.cq_entries as usize * size_of::<IpCqe>();
        let sqe_sz = p.sq_entries as usize * size_of::<IpSqe>();

        let sq_base = unsafe {
            mmap(ptr::null_mut(), sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IP_OFF_SQ_RING)
        };
        if sq_base == MAP_FAILED {
            let err = io::Error::last_os_error();
            unsafe { close(fd) };
            return Err(err);
        }
        let cq_base = unsafe {
            mmap(ptr::null_mut(), cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IP_OFF_CQ_RING)
        };
        if cq_base == MAP_FAILED {
            let err = io::Error::last_os_error();
            unsafe {
                munmap(sq_base, sq_sz);
                close(fd);
            }
            return Err(err);
        }
        let sqe_base = unsafe {
            mmap(ptr::null_mut(), sqe_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IP_OFF_SQES)
        };
        if sqe_base == MAP_FAILED {
            let err = io::Error::last_os_error();
            unsafe {
                munmap(cq_base, cq_sz);
                munmap(sq_base, sq_sz);
                close(fd);
            }
            return Err(err);
        }

        unsafe {
            let sq_mask = *(sq_base.add(p.sq_off.ring_mask as usize) as *const u32);
            let cq_mask = *(cq_base.add(p.cq_off.ring_mask as usize) as *const u32);
            Ok(Self {
                fd,
                sq_base,
                cq_base,
                sqe_base,
                sq_sz,
                cq_sz,
                sqe_sz,
                sq_tail: sq_base.add(p.sq_off.tail as usize) as *const AtomicU32,
                sq_mask,
                sq_array: sq_base.add(p.sq_off.array as usize) as *mut u32,
                cq_head: cq_base.add(p.cq_off.head as usize) as *const AtomicU32,
                cq_tail: cq_base.add(p.cq_off.tail as usize) as *const AtomicU32,
                cq_mask,
                sqes: sqe_base as *mut IpSqe,
                cqes: cq_base.add(p.cq_off.cqes as usize) as *const IpCqe,
            })
        }
    }

    pub fn submit(&mut self, batch: &[IpSqe], failed: &mut u64) -> i32 {
        if batch.is_empty() {
            return 0;
        }
        unsafe {
            let mut tail = (*self.sq_tail).load(Ordering::Relaxed);
            for sqe in batch {
                let idx = (tail & self.sq_mask) as usize;
                self.sqes.add(idx).write(*sqe);
                self.sq_array.add(idx).write(idx as u32);
                tail = tail.wrapping_add(1);
            }
            (*self.sq_tail).store(tail, Ordering::Release);

            let n = batch.len() as u32;
            let rc = syscall(
                SYS_IO_URING_ENTER,
                self.fd,
                n,
                n,
                IP_ENTER_GETEVENTS,
                ptr::null::<u8>(),
                0usize,
            ) as i32;
            if rc < 0 {
                return -1;
            }

            let mut head = (*self.cq_head).load(Ordering::Acquire);
            let ctail = (*self.cq_tail).load(Ordering::Acquire);
            while head != ctail {
                let cqe = &*self.cqes.add((head & self.cq_mask) as usize);
                if cqe.res < 0 {
                    *failed += 1;
                }
                head = head.wrapping_add(1);
            }
            (*self.cq_head).store(head, Ordering::Release);
        }
        0
    }

    pub fn make_fadvise_sqe(fd: i32, off: u64, len: u32, user_data: u64) -> IpSqe {
        IpSqe {
            opcode: IP_OP_FADVISE,
            fd,
            off,
            len,
            op_flags: sys::POSIX_FADV_WILLNEED as u32,
            user_data,
            ..Default::default()
        }
    }
}

impl Drop for IoUring {
    fn drop(&mut self) {
        unsafe {
            if !self.sqe_base.is_null() {
                munmap(self.sqe_base, self.sqe_sz);
            }
            if !self.cq_base.is_null() {
                munmap(self.cq_base, self.cq_sz);
            }
            if !self.sq_base.is_null() {
                munmap(self.sq_base, self.sq_sz);
            }
            if self.fd >= 0 {
                close(self.fd);
            }
        }
    }
}
