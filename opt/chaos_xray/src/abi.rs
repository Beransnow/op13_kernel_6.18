use std::ffi::c_void;

pub const XRAY_COMM_LEN: usize = 16;
pub const XRAY_WS_LEN: usize = 32;

pub const EV_SCHED_STALL: u32 = 1;
pub const EV_BINDER_STALL: u32 = 2;
pub const EV_GPU_WAIT: u32 = 3;
pub const EV_GPU_BATCH: u32 = 4;
pub const EV_IO_STALL: u32 = 5;
pub const EV_RECLAIM_STALL: u32 = 6;
pub const EV_FRAME_JANK: u32 = 7;

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct XrayCfg {
    pub sched_thresh_us: u32,
    pub binder_thresh_us: u32,
    pub gpu_thresh_us: u32,
    pub io_thresh_us: u32,
    pub reclaim_thresh_us: u32,
    pub frame_thresh_us: u32,
    pub filter_tgid: u32,
    pub pad: u32,
}

impl Default for XrayCfg {
    fn default() -> Self {
        Self {
            sched_thresh_us: 4000,
            binder_thresh_us: 8000,
            gpu_thresh_us: 8000,
            io_thresh_us: 10000,
            reclaim_thresh_us: 2000,
            frame_thresh_us: 12000,
            filter_tgid: 0,
            pad: 0,
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct XrayEvent {
    pub ts_ns: u64,
    pub kind: u32,
    pub delay_us: u32,
    pub pid: u32,
    pub tgid: u32,
    pub peer_pid: u32,
    pub hog_pid: u32,
    pub cpu: u32,
    pub aux0: u32,
    pub aux1: u32,
    pub aux2: u32,
    pub comm: [u8; XRAY_COMM_LEN],
    pub peer_comm: [u8; XRAY_COMM_LEN],
    pub hog_comm: [u8; XRAY_COMM_LEN],
    pub pad: [u8; 32],
}

impl Default for XrayEvent {
    fn default() -> Self {
        Self {
            ts_ns: 0, kind: 0, delay_us: 0, pid: 0, tgid: 0,
            peer_pid: 0, hog_pid: 0, cpu: 0, aux0: 0, aux1: 0, aux2: 0,
            comm: [0; XRAY_COMM_LEN],
            peer_comm: [0; XRAY_COMM_LEN],
            hog_comm: [0; XRAY_COMM_LEN],
            pad: [0; 32],
        }
    }
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct XrayProcStat {
    pub cpu_ns: u64,
    pub wakeups: u64,
    pub sched_stalls: u32,
    pub binder_stalls: u32,
    pub gpu_stalls: u32,
    pub io_stalls: u32,
    pub reclaim_stalls: u32,
    pub frames: u32,
    pub frame_janks: u32,
    pub pad: u32,
    pub comm: [u8; XRAY_COMM_LEN],
}

#[repr(C)]
#[derive(Clone, Copy, Debug)]
pub struct XrayWsKey {
    pub name: [u8; XRAY_WS_LEN],
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct XrayWsStat {
    pub count: u64,
    pub last_ts: u64,
}

#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
pub struct XrayGlobalStats {
    pub ev_sched: u64,
    pub ev_binder: u64,
    pub ev_gpu_wait: u64,
    pub ev_gpu_batch: u64,
    pub ev_io: u64,
    pub ev_reclaim: u64,
    pub ev_frame_jank: u64,
    pub rb_drops: u64,
    pub switches: u64,
    pub binder_tx: u64,
    pub gpu_batches: u64,
    pub block_reqs: u64,
    pub ws_events: u64,
    pub frames_total: u64,
    pub gpu_freq_mhz: u32,
    pub gpu_busy_pct: u32,
    pub gpu_therm_mhz: u32,
    pub last_frame_us: u32,
    pub max_frame_us: u32,
    pub pad: u32,
}

const _: () = assert!(std::mem::size_of::<XrayCfg>() == 32);
const _: () = assert!(std::mem::size_of::<XrayEvent>() == 128);
const _: () = assert!(std::mem::size_of::<XrayProcStat>() == 64);
const _: () = assert!(std::mem::size_of::<XrayWsKey>() == 32);
const _: () = assert!(std::mem::size_of::<XrayWsStat>() == 16);
const _: () = assert!(std::mem::size_of::<XrayGlobalStats>() == 136);

pub fn cstr_buf(buf: &[u8]) -> String {
    let end = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
    String::from_utf8_lossy(&buf[..end]).into_owned()
}

pub fn kind_name(kind: u32) -> &'static str {
    match kind {
        EV_SCHED_STALL => "SCHED",
        EV_BINDER_STALL => "BINDER",
        EV_GPU_WAIT => "GPU_WAIT",
        EV_GPU_BATCH => "GPU_BATCH",
        EV_IO_STALL => "UFS_IO",
        EV_RECLAIM_STALL => "RECLAIM",
        EV_FRAME_JANK => "FRAME_JANK",
        _ => "UNKNOWN",
    }
}

pub type EvCallback = extern "C" fn(*mut c_void, *const XrayEvent);
pub type ProcCallback = extern "C" fn(*mut c_void, u32, *const XrayProcStat);
pub type WsCallback = extern "C" fn(*mut c_void, *const XrayWsKey, *const XrayWsStat);

#[repr(C)]
pub struct XrayHandle {
    _priv: [u8; 0],
}

#[cfg(not(test))]
extern "C" {
    pub fn xray_ffi_open(
        cfg: *const XrayCfg,
        cb: EvCallback,
        cb_ctx: *mut c_void,
        out_attached: *mut i32,
        out_total: *mut i32,
        out_uprobe: *mut i32,
    ) -> *mut XrayHandle;
    pub fn xray_ffi_poll(h: *mut XrayHandle, timeout_ms: i32) -> i32;
    pub fn xray_ffi_read_stats(h: *mut XrayHandle, out: *mut XrayGlobalStats) -> i32;
    pub fn xray_ffi_iter_procs(h: *mut XrayHandle, cb: ProcCallback, ctx: *mut c_void) -> i32;
    pub fn xray_ffi_iter_ws(h: *mut XrayHandle, cb: WsCallback, ctx: *mut c_void) -> i32;
    pub fn xray_ffi_close(h: *mut XrayHandle);
    pub fn signal(sig: i32, handler: extern "C" fn(i32)) -> usize;
}

#[cfg(test)]
pub unsafe fn xray_ffi_open(
    _cfg: *const XrayCfg,
    _cb: EvCallback,
    _cb_ctx: *mut c_void,
    _out_attached: *mut i32,
    _out_total: *mut i32,
    _out_uprobe: *mut i32,
) -> *mut XrayHandle {
    std::ptr::null_mut()
}
#[cfg(test)]
pub unsafe fn xray_ffi_poll(_h: *mut XrayHandle, _timeout_ms: i32) -> i32 { 0 }
#[cfg(test)]
pub unsafe fn xray_ffi_read_stats(_h: *mut XrayHandle, _out: *mut XrayGlobalStats) -> i32 { -1 }
#[cfg(test)]
pub unsafe fn xray_ffi_iter_procs(_h: *mut XrayHandle, _cb: ProcCallback, _ctx: *mut c_void) -> i32 { 0 }
#[cfg(test)]
pub unsafe fn xray_ffi_iter_ws(_h: *mut XrayHandle, _cb: WsCallback, _ctx: *mut c_void) -> i32 { 0 }
#[cfg(test)]
pub unsafe fn xray_ffi_close(_h: *mut XrayHandle) {}
#[cfg(test)]
pub unsafe fn signal(_sig: i32, _handler: extern "C" fn(i32)) -> usize { 0 }
