//! Zero-unload on-device ABBA benchmark harness (`chaos bench abba`).
//!
//! Compares `v8.0 static auto` (A: `mpc_lut.flags = 0`) vs `v9.0 MPC` (B: live 100ms LUT)
//! in strict A -> B -> B -> A alternation WITHOUT ever unloading `sched_ext` (100% immune
//! to vendor `walt.c:2968` hot-unload panic).

use std::fs;
use std::path::Path;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};

use crate::abi::{
    chaos_ffi_map_lookup, close, ChaosCpuSnap, ChaosMpcLut, CHAOS_NR_CPUS, CHAOS_PIN_CPU_SNAP,
    STAT_C1_PROMOTE, STAT_DVFS_SET, STAT_LAT_GE8M, STAT_LAT_LT200, STAT_LAT_LT2M, STAT_LAT_LT50,
    STAT_LAT_LT500, STAT_LAT_LT8M, STAT_MPC_FALLBACK, STAT_MPC_LUT_HIT, STAT_PMU_MEMWALL_SAVE,
};
use crate::energy::EnergyModel;
use crate::sensors::{
    bpf_open_pinned, diff_time_in_state, read_battery_power, read_mpc_lut_pinned,
    read_stats_totals_pinned, read_time_in_state, write_mpc_lut_pinned,
};
use std::ffi::c_void;

fn read_cpu_busy_ns_all() -> [u64; CHAOS_NR_CPUS] {
    let mut out = [0u64; CHAOS_NR_CPUS];
    let fd = bpf_open_pinned(CHAOS_PIN_CPU_SNAP);
    if fd < 0 {
        return out;
    }
    for cpu in 0..CHAOS_NR_CPUS {
        let key = cpu as u32;
        let mut sn = ChaosCpuSnap::default();
        if unsafe {
            chaos_ffi_map_lookup(
                fd,
                &key as *const u32 as *const c_void,
                &mut sn as *mut ChaosCpuSnap as *mut c_void,
            ) == 0
        } {
            out[cpu] = sn.busy_total_ns;
        }
    }
    unsafe { close(fd) };
    out
}

fn measured_cluster_cores(pre: &[u64; CHAOS_NR_CPUS], post: &[u64; CHAOS_NR_CPUS], elapsed_s: f64, fb_c0: f64, fb_c1: f64) -> (f64, f64) {
    let denom = (elapsed_s * 1e9).max(1.0);
    let c0: f64 = (0..6).map(|i| post[i].saturating_sub(pre[i]) as f64 / denom).sum();
    let c1: f64 = (6..8).map(|i| post[i].saturating_sub(pre[i]) as f64 / denom).sum();
    if c0 + c1 > 0.2 {
        (c0.clamp(0.0, 6.0), c1.clamp(0.0, 2.0))
    } else {
        (fb_c0, fb_c1)
    }
}

pub const CHAOS_MPC_PAUSE_FILE: &str = "/data/adb/chaos/mpc.pause";

#[derive(Clone, Copy, Debug, Default)]
struct PhaseMetrics {
    coupled_mops_s: f64,
    coupled_c0_mhz: f64,
    coupled_c1_mhz: f64,
    coupled_em_mw: f64,
    coupled_batt_mw: f64,
    memwall_msteps_s: f64,
    memwall_c0_mhz: f64,
    memwall_em_mw: f64,
    memwall_mj_per_mstep: f64,
    compute_gops_s: f64,
    compute_em_mw: f64,
    compute_mj_per_gop: f64,
    t0_lat_n: u64,
    t0_lt200_pct: f64,
    t0_ge500_pct: f64,
    c1_promotes: u64,
    memwall_saves: u64,
    mpc_hits: u64,
    mpc_fallbacks: u64,
    dvfs_sets: u64,
}

fn tis_avg_mhz_and_em_mw(em: &EnergyModel, cluster: usize, delta: &[(u32, u64)], active_cores: f64) -> (f64, f64) {
    let tot: u64 = delta.iter().map(|(_, dt)| *dt).sum();
    if tot == 0 {
        return (0.0, 0.0);
    }
    let mut w_mhz = 0.0f64;
    let mut w_keas = 0.0f64;
    for &(fk, dt) in delta {
        let f = dt as f64;
        w_mhz += (fk as f64 / 1000.0) * f;
        w_keas += em.opp_for_freq(cluster, fk).power_eas * 1e-3 * f;
    }
    let avg_mhz = w_mhz / tot as f64;
    let avg_keas = w_keas / tot as f64;
    let theta = if cluster == 0 { em.theta[0] } else { em.theta[1] };
    (avg_mhz, avg_keas * theta * active_cores)
}

/// Set live MPC mode without touching `sched_ext` attachment.
pub fn set_mpc_paused(paused: bool) -> bool {
    if paused {
        if let Some(parent) = Path::new(CHAOS_MPC_PAUSE_FILE).parent() {
            let _ = fs::create_dir_all(parent);
        }
        let _ = fs::write(CHAOS_MPC_PAUSE_FILE, "1\n");
        let zero_lut = ChaosMpcLut::default();
        write_mpc_lut_pinned(&zero_lut)
    } else {
        let _ = fs::remove_file(CHAOS_MPC_PAUSE_FILE);
        true
    }
}

/// Workload 1: Coupled-rail mixed load (1 heavy high-IPC thread + 4 medium duty-cycled siblings).
fn run_coupled_mixed(em: &EnergyModel, dur_s: u64, cell_mult: f64) -> (f64, f64, f64, f64, f64) {
    let stop = Arc::new(AtomicBool::new(false));
    let heavy_ops = Arc::new(AtomicU64::new(0));
    let sib_ops = Arc::new(AtomicU64::new(0));

    let p0_pre = read_time_in_state(0);
    let p6_pre = read_time_in_state(6);
    let busy_pre = read_cpu_busy_ns_all();
    let t0 = Instant::now();

    // 1 heavy compute thread (continuous ALU/FMA chain)
    let st_h = stop.clone();
    let ho = heavy_ops.clone();
    let h_handle = thread::spawn(move || {
        let mut x: u64 = 0x9e37_79b9_7f4a_7c15;
        let mut y: u64 = 0xbf58_476d_1ce4_e5b9;
        let mut iters = 0u64;
        while !st_h.load(Ordering::Relaxed) {
            for _ in 0..2048 {
                x = x.wrapping_mul(6364136223846793005).wrapping_add(y ^ 1);
                y = y.rotate_left(17).wrapping_add(x);
            }
            iters += 2048;
        }
        std::hint::black_box(x ^ y);
        ho.store(iters, Ordering::Relaxed);
    });

    // 4 sibling medium-load threads (~32% duty cycle: 1.6ms work + 3.4ms sleep)
    let mut sib_handles = Vec::new();
    for tid in 0..4u64 {
        let st = stop.clone();
        let so = sib_ops.clone();
        sib_handles.push(thread::spawn(move || {
            let mut acc: u64 = 0x1234_5678u64.wrapping_add(tid * 97);
            let mut iters = 0u64;
            while !st.load(Ordering::Relaxed) {
                let burst_end = Instant::now() + Duration::from_micros(1600);
                while Instant::now() < burst_end {
                    for _ in 0..512 {
                        acc = acc.wrapping_mul(2862933555777941757).wrapping_add(3037000493);
                    }
                    iters += 512;
                }
                thread::sleep(Duration::from_micros(3400));
            }
            std::hint::black_box(acc);
            so.fetch_add(iters, Ordering::Relaxed);
        }));
    }

    let mut batt_sum = 0.0f64;
    let mut batt_n = 0u32;
    let deadline = t0 + Duration::from_secs(dur_s);
    while Instant::now() < deadline {
        thread::sleep(Duration::from_millis(250));
        let pw = read_battery_power(cell_mult);
        if pw.discharging && pw.meas_power_mw > 100.0 {
            batt_sum += pw.meas_power_mw;
            batt_n += 1;
        }
    }
    stop.store(true, Ordering::Relaxed);
    let _ = h_handle.join();
    for h in sib_handles {
        let _ = h.join();
    }
    let elapsed = t0.elapsed().as_secs_f64().max(0.1);
    let busy_post = read_cpu_busy_ns_all();
    let p0_d = diff_time_in_state(&p0_pre, &read_time_in_state(0));
    let p6_d = diff_time_in_state(&p6_pre, &read_time_in_state(6));

    let (c0_cores, c1_cores) = measured_cluster_cores(&busy_pre, &busy_post, elapsed, 1.80, 0.55);
    let (c0_mhz, c0_mw) = tis_avg_mhz_and_em_mw(em, 0, &p0_d, c0_cores);
    let (c1_mhz, c1_mw) = tis_avg_mhz_and_em_mw(em, 1, &p6_d, c1_cores);
    let total_ops = heavy_ops.load(Ordering::Relaxed) + sib_ops.load(Ordering::Relaxed);
    let mops_s = (total_ops as f64 / 1e6) / elapsed;
    let batt_mw = if batt_n > 0 { batt_sum / batt_n as f64 } else { 0.0 };
    (mops_s, c0_mhz, c1_mhz, c0_mw + c1_mw, batt_mw)
}

/// Workload 2: Pure DRAM memory-wall pointer chasing over 48 MiB array (4x > 12 MiB Oryon L2).
fn run_memwall(em: &EnergyModel, dur_s: u64) -> (f64, f64, f64, f64) {
    // 48 MiB random cacheline-strided permutation (786,432 x 64B cachelines = 50.3 MiB)
    const LINES: usize = 786_432;
    let mut next = vec![0u32; LINES * 16];
    let mut order: Vec<usize> = (0..LINES).collect();
    // Deterministic Fisher-Yates shuffle (single cycle across all 64B cachelines)
    let mut rng: u64 = 0x517c_c1b7_2722_0a95;
    for i in (1..LINES).rev() {
        rng = rng.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let j = (rng as usize) % (i + 1);
        order.swap(i, j);
    }
    for i in 0..LINES {
        let cur = order[i];
        let nxt = order[(i + 1) % LINES];
        next[cur * 16] = (nxt * 16) as u32;
    }
    let next = Arc::new(next);
    let stop = Arc::new(AtomicBool::new(false));
    let steps = Arc::new(AtomicU64::new(0));

    let p0_pre = read_time_in_state(0);
    let p6_pre = read_time_in_state(6);
    let busy_pre = read_cpu_busy_ns_all();
    let t0 = Instant::now();

    let mut handles = Vec::new();
    for t in 0..2usize {
        let buf = next.clone();
        let st = stop.clone();
        let sc = steps.clone();
        handles.push(thread::spawn(move || {
            let mut idx = (t * (LINES / 2) * 16) as usize;
            let mut cnt = 0u64;
            while !st.load(Ordering::Relaxed) {
                for _ in 0..1024 {
                    idx = unsafe { *buf.get_unchecked(idx) } as usize;
                }
                cnt += 1024;
            }
            std::hint::black_box(idx);
            sc.fetch_add(cnt, Ordering::Relaxed);
        }));
    }

    thread::sleep(Duration::from_secs(dur_s));
    stop.store(true, Ordering::Relaxed);
    for h in handles {
        let _ = h.join();
    }
    let elapsed = t0.elapsed().as_secs_f64().max(0.1);
    let busy_post = read_cpu_busy_ns_all();
    let p0_d = diff_time_in_state(&p0_pre, &read_time_in_state(0));
    let p6_d = diff_time_in_state(&p6_pre, &read_time_in_state(6));
    let (c0_cores, c1_cores) = measured_cluster_cores(&busy_pre, &busy_post, elapsed, 1.85, 0.25);
    let (c0_mhz, c0_mw) = tis_avg_mhz_and_em_mw(em, 0, &p0_d, c0_cores);
    let (_c1_mhz, c1_mw) = tis_avg_mhz_and_em_mw(em, 1, &p6_d, c1_cores);
    let em_mw = c0_mw + c1_mw;
    let msteps = steps.load(Ordering::Relaxed) as f64 / 1e6;
    let msteps_s = msteps / elapsed;
    let mj_per_mstep = (em_mw * elapsed) / msteps.max(1e-6);
    (msteps_s, c0_mhz, em_mw, mj_per_mstep)
}

/// Workload 3: High-IPC compute burst (2 full-utilization threads).
fn run_compute(em: &EnergyModel, dur_s: u64) -> (f64, f64, f64) {
    let stop = Arc::new(AtomicBool::new(false));
    let ops = Arc::new(AtomicU64::new(0));
    let p0_pre = read_time_in_state(0);
    let p6_pre = read_time_in_state(6);
    let busy_pre = read_cpu_busy_ns_all();
    let t0 = Instant::now();

    let mut handles = Vec::new();
    for t in 0..2u64 {
        let st = stop.clone();
        let oc = ops.clone();
        handles.push(thread::spawn(move || {
            let mut a = 1.0001f64 + t as f64 * 0.01;
            let mut b = 0.9999f64;
            let mut c = 1.0002f64;
            let mut d = 0.9998f64;
            let mut cnt = 0u64;
            while !st.load(Ordering::Relaxed) {
                for _ in 0..4096 {
                    a = a * b + 1e-9;
                    c = c * d + 1e-9;
                    b = b * 1.0000001 + 1e-12;
                    d = d * 0.9999999 + 1e-12;
                }
                cnt += 4096 * 8;
            }
            std::hint::black_box(a + b + c + d);
            oc.fetch_add(cnt, Ordering::Relaxed);
        }));
    }

    thread::sleep(Duration::from_secs(dur_s));
    stop.store(true, Ordering::Relaxed);
    for h in handles {
        let _ = h.join();
    }
    let elapsed = t0.elapsed().as_secs_f64().max(0.1);
    let busy_post = read_cpu_busy_ns_all();
    let p0_d = diff_time_in_state(&p0_pre, &read_time_in_state(0));
    let p6_d = diff_time_in_state(&p6_pre, &read_time_in_state(6));
    let (c0_cores, c1_cores) = measured_cluster_cores(&busy_pre, &busy_post, elapsed, 1.0, 1.0);
    let (_c0_mhz, c0_mw) = tis_avg_mhz_and_em_mw(em, 0, &p0_d, c0_cores);
    let (_c1_mhz, c1_mw) = tis_avg_mhz_and_em_mw(em, 1, &p6_d, c1_cores);
    let em_mw = c0_mw + c1_mw;
    let gops = ops.load(Ordering::Relaxed) as f64 / 1e9;
    let gops_s = gops / elapsed;
    let mj_per_gop = (em_mw * elapsed) / gops.max(1e-6);
    (gops_s, em_mw, mj_per_gop)
}

fn run_one_phase(label: &str, mpc_on: bool, em: &EnergyModel, secs: u64, cell_mult: f64) -> PhaseMetrics {
    set_mpc_paused(!mpc_on);
    // Wait for guard daemon to push fresh LUT (or confirm static fallback).
    thread::sleep(Duration::from_millis(600));
    if mpc_on {
        if let Some(lut) = read_mpc_lut_pinned() {
            if lut.flags & 1 == 0 {
                eprintln!("chaos bench: WARN: mpc_lut not active during phase '{label}' (is 'chaos guard' running?)");
            }
        }
    }

    let st_pre = read_stats_totals_pinned().unwrap_or([0; crate::abi::STAT_NR]);

    let (coupled_mops_s, coupled_c0_mhz, coupled_c1_mhz, coupled_em_mw, coupled_batt_mw) =
        run_coupled_mixed(em, secs, cell_mult);
    let (memwall_msteps_s, memwall_c0_mhz, memwall_em_mw, memwall_mj_per_mstep) =
        run_memwall(em, secs);
    let (compute_gops_s, compute_em_mw, compute_mj_per_gop) = run_compute(em, secs);

    let st_post = read_stats_totals_pinned().unwrap_or([0; crate::abi::STAT_NR]);
    let d = |i: usize| st_post[i].saturating_sub(st_pre[i]);
    let lt50 = d(STAT_LAT_LT50);
    let lt200 = d(STAT_LAT_LT200);
    let lt500 = d(STAT_LAT_LT500);
    let lt2m = d(STAT_LAT_LT2M);
    let lt8m = d(STAT_LAT_LT8M);
    let ge8m = d(STAT_LAT_GE8M);
    let lat_n = lt50 + lt200 + lt500 + lt2m + lt8m + ge8m;
    let lt200_pct = if lat_n > 0 {
        100.0 * (lt50 + lt200) as f64 / lat_n as f64
    } else {
        0.0
    };
    let ge500_pct = if lat_n > 0 {
        100.0 * (lt2m + lt8m + ge8m) as f64 / lat_n as f64
    } else {
        0.0
    };

    let m = PhaseMetrics {
        coupled_mops_s,
        coupled_c0_mhz,
        coupled_c1_mhz,
        coupled_em_mw,
        coupled_batt_mw,
        memwall_msteps_s,
        memwall_c0_mhz,
        memwall_em_mw,
        memwall_mj_per_mstep,
        compute_gops_s,
        compute_em_mw,
        compute_mj_per_gop,
        t0_lat_n: lat_n,
        t0_lt200_pct: lt200_pct,
        t0_ge500_pct: ge500_pct,
        c1_promotes: d(STAT_C1_PROMOTE),
        memwall_saves: d(STAT_PMU_MEMWALL_SAVE),
        mpc_hits: d(STAT_MPC_LUT_HIT),
        mpc_fallbacks: d(STAT_MPC_FALLBACK),
        dvfs_sets: d(STAT_DVFS_SET),
    };
    println!(
        "  [{label}] coupled={:.1}Mops/s (C0={:.0}MHz C1={:.0}MHz EM={:.0}mW) | memwall={:.2}Ms/s (C0={:.0}MHz {:.1}mJ/Ms) | compute={:.2}Gops/s ({:.1}mJ/Gop) | T0<200us={:.1}% >=500us={:.2}% | mpc_hit={} fb={}",
        m.coupled_mops_s, m.coupled_c0_mhz, m.coupled_c1_mhz, m.coupled_em_mw,
        m.memwall_msteps_s, m.memwall_c0_mhz, m.memwall_mj_per_mstep,
        m.compute_gops_s, m.compute_mj_per_gop,
        m.t0_lt200_pct, m.t0_ge500_pct, m.mpc_hits, m.mpc_fallbacks
    );
    m
}

fn avg2(a: PhaseMetrics, b: PhaseMetrics) -> PhaseMetrics {
    PhaseMetrics {
        coupled_mops_s: 0.5 * (a.coupled_mops_s + b.coupled_mops_s),
        coupled_c0_mhz: 0.5 * (a.coupled_c0_mhz + b.coupled_c0_mhz),
        coupled_c1_mhz: 0.5 * (a.coupled_c1_mhz + b.coupled_c1_mhz),
        coupled_em_mw: 0.5 * (a.coupled_em_mw + b.coupled_em_mw),
        coupled_batt_mw: 0.5 * (a.coupled_batt_mw + b.coupled_batt_mw),
        memwall_msteps_s: 0.5 * (a.memwall_msteps_s + b.memwall_msteps_s),
        memwall_c0_mhz: 0.5 * (a.memwall_c0_mhz + b.memwall_c0_mhz),
        memwall_em_mw: 0.5 * (a.memwall_em_mw + b.memwall_em_mw),
        memwall_mj_per_mstep: 0.5 * (a.memwall_mj_per_mstep + b.memwall_mj_per_mstep),
        compute_gops_s: 0.5 * (a.compute_gops_s + b.compute_gops_s),
        compute_em_mw: 0.5 * (a.compute_em_mw + b.compute_em_mw),
        compute_mj_per_gop: 0.5 * (a.compute_mj_per_gop + b.compute_mj_per_gop),
        t0_lat_n: (a.t0_lat_n + b.t0_lat_n) / 2,
        t0_lt200_pct: 0.5 * (a.t0_lt200_pct + b.t0_lt200_pct),
        t0_ge500_pct: 0.5 * (a.t0_ge500_pct + b.t0_ge500_pct),
        c1_promotes: (a.c1_promotes + b.c1_promotes) / 2,
        memwall_saves: (a.memwall_saves + b.memwall_saves) / 2,
        mpc_hits: (a.mpc_hits + b.mpc_hits) / 2,
        mpc_fallbacks: (a.mpc_fallbacks + b.mpc_fallbacks) / 2,
        dvfs_sets: (a.dvfs_sets + b.dvfs_sets) / 2,
    }
}

pub fn cmd_bench_abba(args: &[String]) -> i32 {
    let mut secs = 3u64;
    let mut i = 0;
    while i < args.len() {
        if args[i] == "--secs" {
            if let Some(v) = args.get(i + 1).and_then(|s| s.parse::<u64>().ok()) {
                secs = v.clamp(1, 15);
            }
            i += 2;
        } else {
            i += 1;
        }
    }

    let em = EnergyModel::load_or_default();
    let cell_mult = if Path::new("/sys/class/oplus_chg/battery/battery_log_content").exists() {
        2.0
    } else {
        1.0
    };
    let was_paused = Path::new(CHAOS_MPC_PAUSE_FILE).exists();
    let pw = read_battery_power(cell_mult);

    let p0_max = fs::read_to_string("/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq")
        .unwrap_or_default()
        .trim()
        .to_owned();
    let p6_max = fs::read_to_string("/sys/devices/system/cpu/cpufreq/policy6/scaling_max_freq")
        .unwrap_or_default()
        .trim()
        .to_owned();
    let batt_stat = fs::read_to_string("/sys/class/power_supply/battery/status")
        .unwrap_or_default()
        .trim()
        .to_owned();

    println!(
        "=== chaos v9.0 Zero-Unload ABBA Benchmark ({secs}s/workload, A=v8.0-static vs B=v9.0-MPC) ==="
    );
    println!(
        "env_check : p0_max={}kHz p6_max={}kHz batt_status={} power_mode={} | rls_updates={} theta=[c0={:.2},c1={:.2}]",
        p0_max,
        p6_max,
        batt_stat,
        if pw.discharging { "battery_2s_live" } else { "usb_em_physics" },
        em.rls_updates, em.theta[0], em.theta[1]
    );
    if p0_max.parse::<u64>().unwrap_or(0) < 3_000_000 || p6_max.parse::<u64>().unwrap_or(0) < 3_500_000 {
        println!("  WARN: CPU scaling_max_freq is throttled/screen-off ({p0_max}/{p6_max}); results will be distorted!");
    }
    if !pw.discharging {
        println!("  NOTE: USB/charging connected (status={batt_stat}); battery mW is not measured (using EM physics model only).");
    }

    let a1 = run_one_phase("A1:static", false, &em, secs, cell_mult);
    let b1 = run_one_phase("B1:mpc   ", true, &em, secs, cell_mult);
    let b2 = run_one_phase("B2:mpc   ", true, &em, secs, cell_mult);
    let a2 = run_one_phase("A2:static", false, &em, secs, cell_mult);

    // Restore prior MPC pause state cleanly and allow guard one tick to refresh LUT.
    set_mpc_paused(was_paused);
    if !was_paused {
        thread::sleep(Duration::from_millis(200));
    }

    let a = avg2(a1, a2);
    let b = avg2(b1, b2);
    let pct = |base: f64, cur: f64| -> f64 {
        if base.abs() > 1e-6 { 100.0 * (cur - base) / base } else { 0.0 }
    };

    println!("\n--- ABBA Summary (Mean A1+A2 vs B1+B2) ---");
    println!(
        "  coupled_mixed : throughput  A={:6.1} vs B={:6.1} Mops/s ({:+5.1}%) | C0_freq A={:4.0} vs B={:4.0} MHz ({:+5.1}%) | EM_pwr A={:5.0} vs B={:5.0} mW ({:+5.1}%)",
        a.coupled_mops_s, b.coupled_mops_s, pct(a.coupled_mops_s, b.coupled_mops_s),
        a.coupled_c0_mhz, b.coupled_c0_mhz, pct(a.coupled_c0_mhz, b.coupled_c0_mhz),
        a.coupled_em_mw, b.coupled_em_mw, pct(a.coupled_em_mw, b.coupled_em_mw),
    );
    if a.coupled_batt_mw > 0.0 && b.coupled_batt_mw > 0.0 {
        println!(
            "  coupled_batt  : 2S_battery  A={:5.0} vs B={:5.0} mW ({:+5.1}%)",
            a.coupled_batt_mw, b.coupled_batt_mw, pct(a.coupled_batt_mw, b.coupled_batt_mw),
        );
    }
    println!(
        "  memwall_dram  : throughput  A={:6.2} vs B={:6.2} Ms/s   ({:+5.1}%) | C0_freq A={:4.0} vs B={:4.0} MHz ({:+5.1}%) | E/work A={:5.1} vs B={:5.1} mJ/Ms ({:+5.1}%)",
        a.memwall_msteps_s, b.memwall_msteps_s, pct(a.memwall_msteps_s, b.memwall_msteps_s),
        a.memwall_c0_mhz, b.memwall_c0_mhz, pct(a.memwall_c0_mhz, b.memwall_c0_mhz),
        a.memwall_mj_per_mstep, b.memwall_mj_per_mstep, pct(a.memwall_mj_per_mstep, b.memwall_mj_per_mstep),
    );
    println!(
        "  compute_ipc   : throughput  A={:6.2} vs B={:6.2} Gops/s ({:+5.1}%) | E/work  A={:5.1} vs B={:5.1} mJ/Gop ({:+5.1}%)",
        a.compute_gops_s, b.compute_gops_s, pct(a.compute_gops_s, b.compute_gops_s),
        a.compute_mj_per_gop, b.compute_mj_per_gop, pct(a.compute_mj_per_gop, b.compute_mj_per_gop),
    );
    println!(
        "  t0_wakeup_lat : <200us A={:5.1}% vs B={:5.1}% | >=500us A={:5.2}% vs B={:5.2}% | memwall_saves A={} vs B={} | mpc_hits B={}",
        a.t0_lt200_pct, b.t0_lt200_pct, a.t0_ge500_pct, b.t0_ge500_pct,
        a.memwall_saves, b.memwall_saves, b.mpc_hits
    );
    0
}
