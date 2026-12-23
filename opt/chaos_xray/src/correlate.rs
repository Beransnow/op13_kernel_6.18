use std::collections::HashMap;
use std::fmt::Write as FmtWrite;

use crate::abi::*;

#[derive(Clone, Debug)]
pub struct StallRecord {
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
    pub comm: String,
    pub peer_comm: String,
    pub hog_comm: String,
}

impl From<&XrayEvent> for StallRecord {
    fn from(e: &XrayEvent) -> Self {
        Self {
            ts_ns: e.ts_ns,
            kind: e.kind,
            delay_us: e.delay_us,
            pid: e.pid,
            tgid: e.tgid,
            peer_pid: e.peer_pid,
            hog_pid: e.hog_pid,
            cpu: e.cpu,
            aux0: e.aux0,
            aux1: e.aux1,
            aux2: e.aux2,
            comm: cstr_buf(&e.comm),
            peer_comm: cstr_buf(&e.peer_comm),
            hog_comm: cstr_buf(&e.hog_comm),
        }
    }
}

impl StallRecord {
    pub fn format_log_line(&self) -> String {
        format!(
            "{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}",
            self.ts_ns, self.kind, self.delay_us, self.pid, self.tgid,
            self.peer_pid, self.hog_pid, self.cpu, self.aux0, self.aux1, self.aux2,
            sanitize_tab(&self.comm), sanitize_tab(&self.peer_comm), sanitize_tab(&self.hog_comm)
        )
    }

    pub fn parse_log_line(line: &str) -> Option<Self> {
        let p: Vec<&str> = line.trim_end_matches(['\r', '\n']).split('\t').collect();
        if p.len() < 14 {
            return None;
        }
        Some(Self {
            ts_ns: p[0].parse().ok()?,
            kind: p[1].parse().ok()?,
            delay_us: p[2].parse().ok()?,
            pid: p[3].parse().ok()?,
            tgid: p[4].parse().ok()?,
            peer_pid: p[5].parse().ok()?,
            hog_pid: p[6].parse().ok()?,
            cpu: p[7].parse().ok()?,
            aux0: p[8].parse().ok()?,
            aux1: p[9].parse().ok()?,
            aux2: p[10].parse().ok()?,
            comm: p[11].to_string(),
            peer_comm: p[12].to_string(),
            hog_comm: p[13].to_string(),
        })
    }

    pub fn summary(&self) -> String {
        let ms = self.delay_us as f64 / 1000.0;
        match self.kind {
            EV_FRAME_JANK => format!(
                "FRAME_JANK {:5.2}ms {}({}) tgid={} base={:.1}ms gpu={}MHz({}%)",
                ms, self.comm, self.pid, self.tgid, self.aux0 as f64 / 1000.0, self.aux1, self.aux2
            ),
            EV_SCHED_STALL => format!(
                "SCHED {:5.2}ms victim={}({}) prio={} cpu={} waker={}({}) hog={}({})",
                ms, self.comm, self.pid, self.aux0, self.cpu,
                self.peer_comm, self.peer_pid, self.hog_comm, self.hog_pid
            ),
            EV_BINDER_STALL => format!(
                "BINDER {:5.2}ms {}({}) -> {}({}) tid={} code={}",
                ms, self.comm, self.pid, self.peer_comm, self.peer_pid, self.hog_pid, self.aux0
            ),
            EV_GPU_WAIT => format!(
                "GPU_WAIT {:5.2}ms {}({}) ctx={} gpu={}MHz({}%)",
                ms, self.comm, self.pid, self.aux0, self.aux1, self.aux2
            ),
            EV_GPU_BATCH => format!(
                "GPU_BATCH {:5.2}ms ctx={} gpu={}MHz inflight={}",
                ms, self.aux0, self.aux1, self.aux2
            ),
            EV_IO_STALL => {
                let c0 = (self.aux1 & 0xff) as u8 as char;
                let c1 = ((self.aux1 >> 8) & 0xff) as u8 as char;
                let rw: String = [c0, c1].iter().filter(|&&c| c.is_ascii_graphic()).collect();
                format!(
                    "UFS_IO {:5.2}ms {}({}) rw={} bytes={}",
                    ms, self.comm, self.pid, if rw.is_empty() { "?" } else { &rw }, self.aux0
                )
            }
            EV_RECLAIM_STALL => format!(
                "RECLAIM {:5.2}ms {}({}) order={} reclaimed={}",
                ms, self.comm, self.pid, self.aux0, self.aux1
            ),
            _ => format!("{} {:5.2}ms pid={}", kind_name(self.kind), ms, self.pid),
        }
    }
}

fn sanitize_tab(s: &str) -> String {
    let clean: String = s.chars().map(|c| if c == '\t' || c == '\n' || c == '\r' { '_' } else { c }).collect();
    if clean.is_empty() { "-".to_string() } else { clean }
}

pub struct CausalChain {
    pub start_ns: u64,
    pub end_ns: u64,
    pub max_delay_us: u32,
    pub has_jank: bool,
    pub events: Vec<StallRecord>,
}

pub fn build_causal_chains(mut events: Vec<StallRecord>, window_ms: u64) -> Vec<CausalChain> {
    if events.is_empty() {
        return Vec::new();
    }
    events.sort_by_key(|e| e.ts_ns);
    let win_ns = window_ms * 1_000_000;
    let mut chains: Vec<CausalChain> = Vec::new();

    for ev in events {
        let is_jank = ev.kind == EV_FRAME_JANK;
        if let Some(last) = chains.last_mut() {
            if ev.ts_ns <= last.end_ns.saturating_add(win_ns) {
                if ev.ts_ns > last.end_ns {
                    last.end_ns = ev.ts_ns;
                }
                if ev.delay_us > last.max_delay_us {
                    last.max_delay_us = ev.delay_us;
                }
                last.has_jank |= is_jank;
                last.events.push(ev);
                continue;
            }
        }
        chains.push(CausalChain {
            start_ns: ev.ts_ns,
            end_ns: ev.ts_ns,
            max_delay_us: ev.delay_us,
            has_jank: is_jank,
            events: vec![ev],
        });
    }
    chains.sort_by(|a, b| {
        b.has_jank.cmp(&a.has_jank)
            .then_with(|| b.max_delay_us.cmp(&a.max_delay_us))
            .then_with(|| b.events.len().cmp(&a.events.len()))
    });
    chains
}

fn pct(sorted: &[u32], p: usize) -> f64 {
    if sorted.is_empty() {
        return 0.0;
    }
    let idx = ((sorted.len() - 1) * p) / 100;
    sorted[idx] as f64 / 1000.0
}

pub fn render_stall_report(events: &[StallRecord], top_chains: usize, jank_only: bool) -> String {
    let mut out = String::new();
    let mut by_kind: HashMap<u32, Vec<u32>> = HashMap::new();
    let mut culprit_counts: HashMap<String, (u32, u32)> = HashMap::new();

    for ev in events {
        by_kind.entry(ev.kind).or_default().push(ev.delay_us);
        let key = if ev.kind == EV_SCHED_STALL && !ev.hog_comm.is_empty() && ev.hog_comm != "-" {
            format!("{} (hog:{})", ev.comm, ev.hog_comm)
        } else {
            format!("{}:{}", kind_name(ev.kind), ev.comm)
        };
        let e = culprit_counts.entry(key).or_insert((0, 0));
        e.0 += 1;
        if ev.delay_us > e.1 {
            e.1 = ev.delay_us;
        }
    }

    let _ = writeln!(out, "--- Stall & Jank Breakdown (total={}) ---", events.len());
    for kind in [
        EV_FRAME_JANK, EV_SCHED_STALL, EV_BINDER_STALL,
        EV_GPU_WAIT, EV_GPU_BATCH, EV_IO_STALL, EV_RECLAIM_STALL,
    ] {
        if let Some(vals) = by_kind.get_mut(&kind) {
            vals.sort_unstable();
            let _ = writeln!(
                out,
                "  {:<10} n={:<5} P50={:6.2}ms P95={:6.2}ms P99={:6.2}ms max={:6.2}ms",
                kind_name(kind),
                vals.len(),
                pct(vals, 50),
                pct(vals, 95),
                pct(vals, 99),
                *vals.last().unwrap_or(&0) as f64 / 1000.0
            );
        }
    }

    if !culprit_counts.is_empty() {
        let mut ranked: Vec<(String, u32, u32)> = culprit_counts
            .into_iter()
            .map(|(k, (n, m))| (k, n, m))
            .collect();
        ranked.sort_by(|a, b| b.1.cmp(&a.1).then_with(|| b.2.cmp(&a.2)));
        let _ = writeln!(out, "--- Top Stall Culprits ---");
        for (name, cnt, max_us) in ranked.into_iter().take(10) {
            let _ = writeln!(out, "  {:<36} hits={:<4} max={:.2}ms", name, cnt, max_us as f64 / 1000.0);
        }
    }

    let mut chains = build_causal_chains(events.to_vec(), 50);
    if jank_only {
        chains.retain(|c| c.has_jank);
    }
    if !chains.is_empty() {
        let _ = writeln!(
            out,
            "--- Worst Causal Chains (50ms window{}, showing top {}) ---",
            if jank_only { ", jank-anchored" } else { "" },
            top_chains.min(chains.len())
        );
        for (i, ch) in chains.iter().take(top_chains).enumerate() {
            let span_ms = (ch.end_ns.saturating_sub(ch.start_ns)) as f64 / 1_000_000.0;
            let tag = if ch.has_jank { "JANK Chain" } else { "Chain" };
            let _ = writeln!(
                out,
                "  [{} #{}] events={} span={:.1}ms worst={:.2}ms",
                tag, i + 1, ch.events.len(), span_ms, ch.max_delay_us as f64 / 1000.0
            );
            for ev in ch.events.iter().take(8) {
                let rel_ms = (ev.ts_ns.saturating_sub(ch.start_ns)) as f64 / 1_000_000.0;
                let _ = writeln!(out, "    +{:5.1}ms {}", rel_ms, ev.summary());
            }
            if ch.events.len() > 8 {
                let _ = writeln!(out, "    ... (+{} more events)", ch.events.len() - 8);
            }
        }
    } else if jank_only {
        let _ = writeln!(out, "--- No FRAME_JANK chains captured (smooth!) ---");
    }
    out
}
