//! 数据面原型的语义测试。
//!
//! 覆盖：广播一致性、latest 覆盖、queue 满、撕裂检测、租约剔除、载荷越界。

use keel_dp::{Overwrite, PublishError, ReadResult, Ring};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::Duration;

fn encode(seq: u64, buf: &mut [u8]) {
    buf[..8].copy_from_slice(&seq.to_le_bytes());
}

fn decode(buf: &[u8]) -> u64 {
    u64::from_le_bytes(buf[..8].try_into().unwrap())
}

#[test]
fn roundtrip_single_reader() {
    let ring = Ring::new(8, 64, 1);
    let r = ring.attach_reader().expect("attach");
    let mut out = [0u8; 64];

    for seq in 0..100u64 {
        let mut msg = [0u8; 64];
        encode(seq, &mut msg);
        assert_eq!(ring.publish(&msg, Overwrite::Forbid).unwrap(), seq);

        match ring.read_next(r, &mut out) {
            ReadResult::Ok(s) => {
                assert_eq!(s, seq);
                assert_eq!(decode(&out), seq);
            }
            other => panic!("期望 Ok，实际 {other:?}"),
        }
    }
    assert_eq!(ring.torn_count(), 0);
}

#[test]
fn payload_too_large_is_rejected() {
    let ring = Ring::new(4, 16, 1);
    let big = [0u8; 32];
    assert_eq!(
        ring.publish(&big, Overwrite::Allow),
        Err(PublishError::PayloadTooLarge)
    );
}

#[test]
fn queue_mode_reports_full_when_slow_reader_holds() {
    let ring = Ring::new(2, 16, 1);
    let r = ring.attach_reader().unwrap();
    let msg = [7u8; 16];

    assert!(ring.publish(&msg, Overwrite::Forbid).is_ok());
    assert!(ring.publish(&msg, Overwrite::Forbid).is_ok());
    // 第三个：读者停在 0，槽位 0 仍被需要
    assert_eq!(
        ring.publish(&msg, Overwrite::Forbid),
        Err(PublishError::Full)
    );

    // 读一条后应重新可写
    let mut out = [0u8; 16];
    assert!(matches!(ring.read_next(r, &mut out), ReadResult::Ok(_)));
    assert!(ring.publish(&msg, Overwrite::Forbid).is_ok());
}

/// 区分两套算法的关键用例（第三轮审计 D-11）。
///
/// K=4，读者落后 K-1=3 条时**必须放行**（槽位还没被需要）；
/// 落后 K 条时**必须阻塞**。旧的"每 K 次查一次、圈首要求 cursor≥seq"实现
/// 会在落后 1 条时就阻塞，无法通过本用例。
#[test]
fn queue_allows_lag_up_to_k_minus_one() {
    const K: usize = 4;
    let ring = Ring::new(K, 16, 1);
    let r = ring.attach_reader().unwrap();
    let mut msg = [0u8; 16];

    // 写满第一圈
    for seq in 0..K as u64 {
        encode(seq, &mut msg);
        assert!(ring.publish(&msg, Overwrite::Forbid).is_ok());
    }

    // 读者读 1 条，落后 2 条
    let mut out = [0u8; 16];
    assert!(matches!(ring.read_next(r, &mut out), ReadResult::Ok(0)));

    // 落后 K-1：放行
    encode(K as u64, &mut msg);
    assert!(
        ring.publish(&msg, Overwrite::Forbid).is_ok(),
        "落后 K-1 条时必须放行"
    );

    // 此刻读者落后 K 条（cursor=1, seq 即将写 K+1，victim=1）→ 必须阻塞
    encode(K as u64 + 1, &mut msg);
    assert_eq!(
        ring.publish(&msg, Overwrite::Forbid),
        Err(PublishError::Full),
        "落后 K 条时必须阻塞"
    );
}

/// 缓存失效的并发缺口（第五轮审计 D-17）。
///
/// 场景：先在没有读者的情况下写满并绕圈（此时水位缓存被设成"无约束"），
/// 然后才 attach 新读者。若缓存失效只依赖"老化"、或只把 cached_min 清 0，
/// 写者会继续放行，绕 K 条后覆盖掉新读者还要的槽。
#[test]
fn no_reader_cache_does_not_swallow_a_late_reader() {
    const K: usize = 4;
    let ring = Ring::new(K, 16, 2);
    let mut msg = [0u8; 16];

    // 没有读者时连写多圈：全部放行，缓存进入"无约束"状态
    for seq in 0..100u64 {
        encode(seq, &mut msg);
        assert!(ring.publish(&msg, Overwrite::Forbid).is_ok());
    }

    // 晚加入的读者从最新（100）开始
    let r = ring.attach_reader().unwrap();

    // 写 100..102 都还没绕到读者需要的槽，应放行
    for seq in 100..103u64 {
        encode(seq, &mut msg);
        assert!(
            ring.publish(&msg, Overwrite::Forbid).is_ok(),
            "seq={seq} 不应阻塞"
        );
    }

    // seq=103 会覆盖槽 3，持有 seq=99 < 100，读者不需要 → 放行
    encode(103, &mut msg);
    assert!(ring.publish(&msg, Overwrite::Forbid).is_ok());

    // seq=104 覆盖槽 0，持有 seq=100，读者尚未消费 → 必须阻塞
    encode(104, &mut msg);
    assert_eq!(
        ring.publish(&msg, Overwrite::Forbid),
        Err(PublishError::Full),
        "晚加入的读者必须被水位保护"
    );
    let _ = r;
}

#[test]
fn latest_mode_overwrites_and_reader_skips_to_newest() {
    let ring = Ring::new(2, 16, 1);
    let r = ring.attach_reader().unwrap();
    let mut out = [0u8; 16];

    for seq in 0..100u64 {
        let mut msg = [0u8; 16];
        encode(seq, &mut msg);
        ring.publish(&msg, Overwrite::Allow).unwrap();
    }

    match ring.read_latest(r, &mut out) {
        ReadResult::Ok(s) => {
            assert_eq!(s, 99, "latest 语义应直接跳到最新一帧");
            assert_eq!(decode(&out), 99);
        }
        other => panic!("期望 Ok(99)，实际 {other:?}"),
    }
}

#[test]
fn torn_read_is_detected_not_silently_returned() {
    let ring = Ring::new(2, 16, 1);
    let r = ring.attach_reader().unwrap(); // cursor = 0

    // 写 4 帧，覆盖槽位 0 两次：slot0 现在持有 seq=2
    for seq in 0..4u64 {
        let mut msg = [0u8; 16];
        encode(seq, &mut msg);
        ring.publish(&msg, Overwrite::Allow).unwrap();
    }

    let mut out = [0u8; 16];
    // 读者仍想读 seq=0，但槽位已被 seq=2 覆盖
    assert_eq!(ring.read_next(r, &mut out), ReadResult::Torn);
    assert_eq!(ring.torn_count(), 1);
}

#[test]
fn dead_reader_is_evicted_and_does_not_stall_writer() {
    let ring = Ring::new(2, 16, 1).with_lease_timeout(Duration::from_millis(5));
    let _r = ring.attach_reader().unwrap();
    let msg = [1u8; 16];

    assert!(ring.publish(&msg, Overwrite::Forbid).is_ok());
    assert!(ring.publish(&msg, Overwrite::Forbid).is_ok());
    assert_eq!(
        ring.publish(&msg, Overwrite::Forbid),
        Err(PublishError::Full)
    );

    // 模拟读者死亡：超过租约期限且不再心跳
    thread::sleep(Duration::from_millis(20));
    assert!(
        ring.publish(&msg, Overwrite::Forbid).is_ok(),
        "读者租约超期后应被剔除，发布者不应被永久阻塞"
    );
    assert_eq!(ring.evicted_count(), 1);
}

#[test]
fn multi_reader_broadcast_sees_monotonic_sequences() {
    const READERS: usize = 4;
    const TOTAL: u64 = 50_000;

    let ring = Arc::new(Ring::new(16, 32, READERS));
    let stop = Arc::new(AtomicBool::new(false));
    let total_read = Arc::new(AtomicU64::new(0));
    let total_torn = Arc::new(AtomicU64::new(0));

    let mut handles = Vec::new();
    for _ in 0..READERS {
        let ring = Arc::clone(&ring);
        let stop = Arc::clone(&stop);
        let total_read = Arc::clone(&total_read);
        let total_torn = Arc::clone(&total_torn);
        handles.push(thread::spawn(move || {
            let r = ring.attach_reader().expect("attach");
            let mut out = [0u8; 32];
            let mut last = None;
            let mut seen = 0u64;
            while !stop.load(Ordering::Relaxed) {
                match ring.read_latest(r, &mut out) {
                    ReadResult::Ok(seq) => {
                        // 单调性
                        if let Some(prev) = last {
                            assert!(seq > prev, "序号必须单调递增: {prev} -> {seq}");
                        }
                        last = Some(seq);
                        // 完整性：载荷内容必须与序号一致（撕裂检测验证）
                        assert_eq!(decode(&out), seq, "载荷与序号不一致，说明读到了撕裂数据");
                        seen += 1;
                    }
                    // 覆盖压力下读到"写入中/已覆盖"是正常现象：丢弃重试即可。
                    // 关键断言在 Ok 分支——绝不允许把撕裂数据当成有效数据返回。
                    ReadResult::Torn => {
                        total_torn.fetch_add(1, Ordering::Relaxed);
                    }
                    ReadResult::Empty => std::hint::spin_loop(),
                    other => panic!("意外结果 {other:?}"),
                }
                ring.touch(r);
            }
            total_read.fetch_add(seen, Ordering::Relaxed);
        }));
    }

    let mut msg = [0u8; 32];
    for seq in 0..TOTAL {
        encode(seq, &mut msg);
        ring.publish(&msg, Overwrite::Allow).unwrap();
        if seq % 1024 == 0 {
            thread::yield_now();
        }
    }
    thread::sleep(Duration::from_millis(20));
    stop.store(true, Ordering::Relaxed);

    for h in handles {
        h.join().unwrap();
    }

    let reads = total_read.load(Ordering::Relaxed);
    assert!(reads >= TOTAL, "四个读者合计至少应看到 TOTAL 条，实际 {reads}");
    assert_eq!(ring.evicted_count(), 0, "正常心跳下不应有读者被剔除");
    assert_eq!(
        total_torn.load(Ordering::Relaxed),
        ring.torn_count(),
        "撕裂计数应与内部计数一致"
    );
    println!(
        "reads={reads} torn={} (撕裂率 {:.4}%)",
        ring.torn_count(),
        ring.torn_count() as f64 / reads as f64 * 100.0
    );
}

#[test]
fn reader_attaching_late_starts_from_newest() {
    let ring = Ring::new(8, 16, 2);
    let mut msg = [0u8; 16];
    for seq in 0..50u64 {
        encode(seq, &mut msg);
        ring.publish(&msg, Overwrite::Allow).unwrap();
    }

    let r = ring.attach_reader().unwrap();
    let mut out = [0u8; 16];
    assert_eq!(ring.read_latest(r, &mut out), ReadResult::Empty, "晚加入者应从最新开始");
    ring.publish(&msg, Overwrite::Allow).unwrap();
    assert!(matches!(ring.read_latest(r, &mut out), ReadResult::Ok(50)));
}
