//! 机制开销微基准。
//!
//! **这不是 IPC 基准**：单进程、同线程，测的是"发布 + 读取"的纯机制成本，
//! 不含系统调用、不含跨进程唤醒。它给出的是一条**理论下限**，
//! 用于判断机制本身是否值得继续投入。
//!
//! 真实对比见 docs/11-metrics.md 的 W1–W6 与 tools/ 下的 bench harness。

use keel_dp::{Overwrite, ReadResult, Ring};
use std::time::Instant;

/// 每个用例的总字节预算，避免大载荷跑到天荒地老。
const BYTE_BUDGET: u64 = 20 * 1024 * 1024 * 1024; // 20 GiB
const MAX_ITERS: u64 = 5_000_000;

fn iters_for(slot: usize) -> u64 {
    ((BYTE_BUDGET / slot as u64).max(10_000)).min(MAX_ITERS)
}

fn bench_roundtrip(slot: usize) {
    let n = iters_for(slot);
    let ring = Ring::new(16, slot, 1);
    let r = ring.attach_reader().unwrap();
    let msg = vec![0xABu8; slot];
    let mut out = vec![0u8; slot];

    for _ in 0..(n / 50).max(1000) {
        ring.publish(&msg, Overwrite::Allow).unwrap();
        let _ = ring.read_latest(r, &mut out);
    }

    let t = Instant::now();
    let mut ok = 0u64;
    for _ in 0..n {
        ring.publish(&msg, Overwrite::Allow).unwrap();
        if let ReadResult::Ok(_) = ring.read_latest(r, &mut out) {
            ok += 1;
        }
    }
    let e = t.elapsed();
    let ns = e.as_nanos() as f64 / n as f64;
    let gbps = (slot as f64 * n as f64) / e.as_secs_f64() / 1e9;
    println!(
        "roundtrip slot={slot:>8}B  {ns:>8.1} ns/op   {gbps:>6.1} GB/s   (ok={ok}/{n}, torn={})",
        ring.torn_count()
    );
}

fn bench_publish_only(slot: usize) {
    let n = iters_for(slot);
    let ring = Ring::new(16, slot, 1);
    let _r = ring.attach_reader().unwrap();
    let msg = vec![0xCDu8; slot];

    for _ in 0..(n / 50).max(1000) {
        ring.publish(&msg, Overwrite::Allow).unwrap();
    }

    let t = Instant::now();
    for _ in 0..n {
        ring.publish(&msg, Overwrite::Allow).unwrap();
    }
    let e = t.elapsed();
    let ns = e.as_nanos() as f64 / n as f64;
    let gbps = (slot as f64 * n as f64) / e.as_secs_f64() / 1e9;
    println!(
        "publish   slot={slot:>8}B  {ns:>8.1} ns/op   {gbps:>6.1} GB/s",
    );
}

fn main() {
    println!("keel-dp 机制微基准（单进程、同线程，非 IPC）");
    println!("{}", "-".repeat(74));
    bench_publish_only(64);
    bench_roundtrip(64);
    bench_roundtrip(4096);
    bench_roundtrip(1 << 20);
    println!();
    println!("说明：ns/op 含一次发布 + 一次最新读取；GB/s 为单核有效载荷吞吐。");
}
