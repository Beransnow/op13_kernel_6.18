use std::fs;
use std::path::Path;

use crate::abi::{
    ChaosTopo, CHAOS_C0_CAP, CHAOS_C0_MASK, CHAOS_C0_START, CHAOS_C1_CAP, CHAOS_C1_MASK,
    CHAOS_C1_START, CHAOS_NR_CPUS, CHAOS_PACK_MASK,
};
use crate::sysfs::{read_sysfs, read_u64_sysfs};

pub fn cpulist_contains(list: &str, cpu: i32) -> bool {
    for part in list.split(',') {
        let part = part.trim();
        if part.is_empty() {
            continue;
        }
        if let Some((a, b)) = part.split_once('-') {
            if let (Ok(lo), Ok(hi)) = (a.trim().parse::<i32>(), b.trim().parse::<i32>()) {
                if cpu >= lo && cpu <= hi {
                    return true;
                }
            }
        } else if let Ok(v) = part.parse::<i32>() {
            if cpu == v {
                return true;
            }
        }
    }
    false
}

fn find_policy_dir_for_cpu(cpu: i32) -> Option<String> {
    for p in 0..CHAOS_NR_CPUS {
        let path = format!("/sys/devices/system/cpu/cpufreq/policy{p}/related_cpus");
        if let Ok(buf) = read_sysfs(&path) {
            if cpulist_contains(&buf, cpu) {
                return Some(format!("/sys/devices/system/cpu/cpufreq/policy{p}"));
            }
        }
    }
    let fallback = format!("/sys/devices/system/cpu/cpu{cpu}/cpufreq/cpuinfo_max_freq");
    if Path::new(&fallback).exists() {
        return Some(format!("/sys/devices/system/cpu/cpu{cpu}/cpufreq"));
    }
    None
}

fn detect_cluster_fmin_perf(rep_cpu: i32, fallback_perf: u32) -> u32 {
    let Some(pdir) = find_policy_dir_for_cpu(rep_cpu) else {
        return fallback_perf;
    };
    let Some(fmin_khz) = read_u64_sysfs(&format!("{pdir}/cpuinfo_min_freq")).filter(|&v| v > 0) else {
        return fallback_perf;
    };
    let Some(fmax_khz) = read_u64_sysfs(&format!("{pdir}/cpuinfo_max_freq")).filter(|&v| v > 0) else {
        return fallback_perf;
    };

    let mut eff_fmin_khz = fmin_khz;
    let em_dir = format!("/sys/kernel/debug/energy_model/cpu{rep_cpu}");
    if let Ok(rd) = fs::read_dir(&em_dir) {
        let mut opps: Vec<(u64, u64)> = Vec::new();
        for ent in rd.flatten() {
            let name = ent.file_name();
            let Some(ns) = name.to_str() else { continue };
            if !ns.starts_with("ps:") {
                continue;
            }
            if let (Some(fq), Some(co)) = (
                read_u64_sysfs(&format!("{em_dir}/{ns}/frequency")),
                read_u64_sysfs(&format!("{em_dir}/{ns}/cost")),
            ) {
                if fq > 0 {
                    opps.push((fq, co));
                }
            }
        }
        opps.sort_by_key(|&(fq, _)| fq);
        for (i, &(_, cost_i)) in opps.iter().enumerate() {
            let ineff = opps[i + 1..].iter().any(|&(_, cost_j)| cost_j <= cost_i);
            if !ineff {
                eff_fmin_khz = opps[i].0;
                break;
            }
        }
    } else if fmin_khz == 384_000 && fmax_khz == 3_532_800 {
        // SM8750 C0 fallback when debugfs EM is unmounted
        if let Ok(freqs) = read_sysfs(&format!("{pdir}/scaling_available_frequencies")) {
            if freqs.contains("556800") {
                eff_fmin_khz = 556_800;
            }
        }
    }

    ((eff_fmin_khz * 1024) / fmax_khz).clamp(1, 512) as u32
}

pub fn detect_soc_topology() -> ChaosTopo {
    let mut caps = [0u32; CHAOS_NR_CPUS];
    let mut present = 0u32;
    let mut min_cap = u32::MAX;
    let mut max_cap = 0u32;

    for cpu in 0..CHAOS_NR_CPUS {
        let path = format!("/sys/devices/system/cpu/cpu{cpu}/cpu_capacity");
        if let Some(cap) = read_u64_sysfs(&path).filter(|&c| c > 0 && c <= 1024) {
            let c = cap as u32;
            caps[cpu] = c;
            present |= 1u32 << cpu;
            min_cap = min_cap.min(c);
            max_cap = max_cap.max(c);
        }
    }

    if present == 0 {
        return ChaosTopo {
            c0_mask: CHAOS_C0_MASK,
            c1_mask: CHAOS_C1_MASK,
            pack_mask: CHAOS_PACK_MASK,
            c0_cap: CHAOS_C0_CAP,
            c1_cap: CHAOS_C1_CAP,
            c0_scale: 1255,
            c0_fmin_perf: 160,
            c1_fmin_perf: 241,
            c0_rep_cpu: CHAOS_C0_START,
            c1_rep_cpu: CHAOS_C1_START,
        };
    }

    let mut t = ChaosTopo::default();
    if min_cap < max_cap {
        for cpu in 0..CHAOS_NR_CPUS {
            if (present & (1u32 << cpu)) == 0 {
                continue;
            }
            if caps[cpu] == max_cap {
                t.c1_mask |= 1u32 << cpu;
            } else {
                t.c0_mask |= 1u32 << cpu;
            }
        }
        t.c0_cap = min_cap;
        t.c1_cap = max_cap;
    } else {
        t.c0_mask = present;
        t.c1_mask = 0;
        t.c0_cap = max_cap;
        t.c1_cap = max_cap;
    }

    let mut pack_cnt = 0;
    for cpu in 0..CHAOS_NR_CPUS {
        if (t.c0_mask & (1u32 << cpu)) == 0 {
            continue;
        }
        if pack_cnt == 0 {
            t.c0_rep_cpu = cpu as u32;
        }
        if pack_cnt < 2 {
            t.pack_mask |= 1u32 << cpu;
            pack_cnt += 1;
        }
    }
    if t.pack_mask == 0 {
        t.pack_mask = CHAOS_PACK_MASK;
    }

    t.c1_rep_cpu = t.c0_rep_cpu;
    if t.c1_mask != 0 {
        for cpu in 0..CHAOS_NR_CPUS {
            if (t.c1_mask & (1u32 << cpu)) != 0 {
                t.c1_rep_cpu = cpu as u32;
                break;
            }
        }
    }

    t.c0_scale = if t.c0_cap > 0 { (1024 * 1024 + t.c0_cap - 1) / t.c0_cap } else { 1024 };
    t.c0_fmin_perf = detect_cluster_fmin_perf(t.c0_rep_cpu as i32, 160);
    t.c1_fmin_perf = if t.c1_mask != 0 {
        detect_cluster_fmin_perf(t.c1_rep_cpu as i32, 241)
    } else {
        t.c0_fmin_perf
    };
    t
}
