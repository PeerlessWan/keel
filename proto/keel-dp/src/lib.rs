//! Keel 数据面参考原型。
//!
//! 核心是一个**单写者广播环**（SPMC），用读者游标 + 水位判断做生命周期管理，
//! 热点路径上**没有任何原子 RMW**——这是相对共享引用计数的根本差异。
//!
//! 这个原型只验证**算法与语义**，不验证 IPC 性能：
//!   - 单进程、单线程写 + 多线程读
//!   - 没有共享内存、没有跨进程崩溃恢复
//!   - 载荷读写走裸拷贝（seqlock 模式），在 Rust 内存模型下属于故意为之的
//!     "可能撕裂 + 事后校验"，C++ 实现里用 fence + relaxed 访问表达同一语义
//!
//! 设计说明见 docs/12-datapath-spec.md。

use std::cell::UnsafeCell;
use std::ptr;
use std::sync::atomic::{AtomicU32, AtomicU64, Ordering};
use std::time::{Duration, Instant};

pub const CACHE_LINE: usize = 64;

const STATE_FREE: u32 = 0;
const STATE_ATTACHED: u32 = 1;
const STATE_EVICTED: u32 = 2;

/// 覆盖策略。
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Overwrite {
    /// 慢读者会阻塞发布者（`queue` 语义）。环满时返回 [`PublishError::Full`]。
    Forbid,
    /// 允许覆盖未消费的槽位（`latest` 语义）。读者靠序号校验自行发现撕裂。
    Allow,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum PublishError {
    /// 载荷超过槽位大小（配置错误，应在加载期拦住）。
    PayloadTooLarge,
    /// 环满且有存活读者尚未消费（仅在 `Overwrite::Forbid` 下出现）。
    Full,
    /// 分发给读者时发现环状态异常（原型中不出现，保留给 C++ 实现）。
    Poisoned,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum ReadResult {
    /// 没有新数据。
    Empty,
    /// 缓冲区太小。
    TooSmall,
    /// 读到撕裂数据：序号校验失败，本次丢弃（`latest` 语义下的正常现象）。
    Torn,
    /// 成功，返回序号。
    Ok(u64),
}

/// 每个读者独占一个缓存行，避免与发布者、其他读者伪共享。
#[repr(align(64))]
struct ReaderSlot {
    /// 下一个待消费的序号。
    cursor: AtomicU64,
    /// 心跳（单调纳秒），用于租约超期判定。
    lease_ns: AtomicU64,
    state: AtomicU32,
    _pid: AtomicU32,
}

impl ReaderSlot {
    fn new() -> Self {
        Self {
            cursor: AtomicU64::new(0),
            lease_ns: AtomicU64::new(0),
            state: AtomicU32::new(STATE_FREE),
            _pid: AtomicU32::new(0),
        }
    }
}

/// 单写者广播环。
///
/// # 并发契约
///
/// * [`publish`](Self::publish) 只能由**一个**线程调用（单写者）
/// * [`read_latest`](Self::read_latest) / [`read_next`](Self::read_next) 只能由
///   该读者自己的线程调用
/// * [`touch`](Self::touch) 由读者线程周期调用，用于租约续期
///
/// 违反上面任一条都会产生数据竞争。
pub struct Ring {
    slot_count: usize,
    slot_size: usize,
    mask: usize,
    latest_seq: AtomicU64,
    /// 发布者私有的缓存水位（最慢存活读者的游标）。仅写者访问，Relaxed 即可。
    cached_min: AtomicU64,
    /// 读者集合的代数：attach / evict 时自增。写者用它判断缓存是否过期。
    readers_epoch: AtomicU64,
    /// 写者记录的、`cached_min` 对应的代数。写者私有。
    cached_epoch: AtomicU64,
    /// 每个槽位最近一次写入的序号，用于撕裂检测。
    slot_seq: Vec<AtomicU64>,
    readers: Vec<ReaderSlot>,
    payload: UnsafeCell<Box<[u8]>>,
    lease_timeout_ns: u64,
    evicted: AtomicU64,
    torn: AtomicU64,
}

// SAFETY: 并发访问由 publish/read 的协议保证（见类型文档）；
// 载荷的读写冲突由 seqlock 语义处理，读者通过序号校验发现撕裂。
unsafe impl Sync for Ring {}

impl Ring {
    /// `slot_count` 必须是 2 的幂；`slot_size` 为单槽字节数。
    pub fn new(slot_count: usize, slot_size: usize, max_readers: usize) -> Self {
        assert!(slot_count.is_power_of_two(), "slot_count 必须是 2 的幂");
        assert!(slot_size > 0, "slot_size 必须大于 0");
        assert!(max_readers > 0, "至少需要一个读者槽位");

        Self {
            slot_count,
            slot_size,
            mask: slot_count - 1,
            latest_seq: AtomicU64::new(0),
            cached_min: AtomicU64::new(0),
            readers_epoch: AtomicU64::new(1),
            cached_epoch: AtomicU64::new(0), // 0 ≠ 1 → 首次发布必重扫
            slot_seq: (0..slot_count).map(|_| AtomicU64::new(u64::MAX)).collect(),
            readers: (0..max_readers).map(|_| ReaderSlot::new()).collect(),
            payload: UnsafeCell::new(vec![0u8; slot_count * slot_size].into_boxed_slice()),
            lease_timeout_ns: Duration::from_millis(100).as_nanos() as u64,
            evicted: AtomicU64::new(0),
            torn: AtomicU64::new(0),
        }
    }

    pub fn with_lease_timeout(mut self, timeout: Duration) -> Self {
        self.lease_timeout_ns = timeout.as_nanos() as u64;
        self
    }

    pub fn slot_count(&self) -> usize {
        self.slot_count
    }

    pub fn slot_size(&self) -> usize {
        self.slot_size
    }

    /// 已发布的总序号（下一个将要分配的序号）。
    pub fn latest_seq(&self) -> u64 {
        self.latest_seq.load(Ordering::Acquire)
    }

    /// 撕裂检测次数（可观测性：这是"读到了正在被覆盖的槽位"的计数）。
    pub fn torn_count(&self) -> u64 {
        self.torn.load(Ordering::Relaxed)
    }

    /// 被租约判定为死亡并剔除的读者数。
    pub fn evicted_count(&self) -> u64 {
        self.evicted.load(Ordering::Relaxed)
    }

    // ---------------------------------------------------------------- 写侧

    /// 发布一条消息，返回序号。
    ///
    /// 热点路径：一次 `copy` + 两次 `Release` 存储，**无 RMW**。
    pub fn publish(&self, data: &[u8], policy: Overwrite) -> Result<u64, PublishError> {
        if data.len() > self.slot_size {
            return Err(PublishError::PayloadTooLarge);
        }

        // 写者独占 latest_seq 的读改写，用 Relaxed 即可（只有本线程写）。
        let seq = self.latest_seq.load(Ordering::Relaxed);
        let idx = (seq as usize) & self.mask;

        if policy == Overwrite::Forbid && !self.reserve_slot(seq) {
            return Err(PublishError::Full);
        }

        // seqlock 写侧：先置"写入中"（奇数标记），再写载荷，最后置稳定值（偶数）。
        // 少了这个奇数标记，读者"先校验后拷贝"会漏掉拷贝期间发生的覆盖。
        self.slot_seq[idx].store((seq << 1) | 1, Ordering::Relaxed);

        // SAFETY: 单写者；读者读到"写入中"会直接返回 Torn，不会使用数据。
        unsafe {
            let buf = &mut *self.payload.get();
            let base = buf.as_mut_ptr().add(idx * self.slot_size);
            ptr::copy_nonoverlapping(data.as_ptr(), base, data.len());
        }

        // 稳定值：seq << 1（最低位 0 表示可读）
        self.slot_seq[idx].store(seq << 1, Ordering::Release);
        self.latest_seq.store(seq + 1, Ordering::Release);

        Ok(seq)
    }

    /// 缓存水位：判断 `queue` 通道能否写入 `seq`。
    ///
    /// 不变式：写 `seq` 会覆盖持有 `seq - K` 的槽位，因此要求**最慢的存活读者**
    /// 已经消费掉它，即 `min_cursor > seq - K`。
    ///
    /// 缓存失效有两个来源，缺一不可：
    ///   1. **老化** —— `seq >= cached_min + K` 时缓存可能过期
    ///   2. **读者集合变化** —— attach / evict 会自增 `readers_epoch`，与 `cached_epoch`
    ///      不一致即重扫。仅靠 (1) 会漏掉"无读者时缓存的 u64::MAX 永不老化"这一路径。
    ///
    /// 哨兵：无存活读者时返回**扫描时刻的 seq**，而不是 `u64::MAX`。
    /// `MAX + K` 在 C++ 里会回绕、在 Rust 里会饱和，两种语义都不再需要。
    fn reserve_slot(&self, seq: u64) -> bool {
        let k = self.slot_count as u64;
        if seq < k {
            return true; // 环还没绕第一圈，没有要覆盖的旧样本
        }

        let epoch = self.readers_epoch.load(Ordering::Acquire);
        let mut min = self.cached_min.load(Ordering::Relaxed);

        if epoch != self.cached_epoch.load(Ordering::Relaxed) || seq >= min.saturating_add(k) {
            min = self.scan_min_cursor(seq);
            // 先写 min 再写 epoch：读者看到新 epoch 时，min 必定已是新值。
            self.cached_min.store(min, Ordering::Relaxed);
            self.cached_epoch.store(epoch, Ordering::Release);
        }
        // victim = seq - K，要求 min > victim
        seq < min.saturating_add(k)
    }

    /// 扫描所有存活读者的游标，返回最小值。**无存活读者时返回传入的 `seq`。**
    /// N 次 acquire 读，无 RMW。只在缓存失效时调用。
    fn scan_min_cursor(&self, seq: u64) -> u64 {
        let now = mono_ns();
        let mut min = seq; // 无约束时等价于"从当前序号起都不会覆盖到读者"

        for r in self.readers.iter() {
            if r.state.load(Ordering::Acquire) != STATE_ATTACHED {
                continue;
            }
            let lease = r.lease_ns.load(Ordering::Relaxed);
            if now.saturating_sub(lease) > self.lease_timeout_ns {
                // 读者已死：从水位计算中剔除，并留下可观测痕迹。
                if r.state
                    .compare_exchange(
                        STATE_ATTACHED,
                        STATE_EVICTED,
                        Ordering::AcqRel,
                        Ordering::Relaxed,
                    )
                    .is_ok()
                {
                    self.evicted.fetch_add(1, Ordering::Relaxed);
                    // 集合变化：让写者的水位缓存失效
                    self.readers_epoch.fetch_add(1, Ordering::Release);
                }
                continue;
            }
            let c = r.cursor.load(Ordering::Acquire);
            if c < min {
                min = c;
            }
        }
        min
    }

    // ---------------------------------------------------------------- 读侧

    /// 注册一个读者，返回其槽位下标。
    pub fn attach_reader(&self) -> Option<usize> {
        for (i, r) in self.readers.iter().enumerate() {
            if r
                .state
                .compare_exchange(
                    STATE_FREE,
                    STATE_ATTACHED,
                    Ordering::AcqRel,
                    Ordering::Relaxed,
                )
                .is_ok()
            {
                let latest = self.latest_seq.load(Ordering::Acquire);
                r.cursor.store(latest, Ordering::Release);
                r.lease_ns.store(mono_ns(), Ordering::Relaxed);
                // 新读者加入：自增代数，让写者的水位缓存失效。
                // 不能用"把 cached_min 清 0"——那与写者的回写存在竞争，
                // 写者可能把 0 盖回旧值。
                self.readers_epoch.fetch_add(1, Ordering::Release);
                return Some(i);
            }
        }
        None
    }

    /// 续期租约。读者应每 `lease_timeout / 3` 调用一次。
    pub fn touch(&self, reader: usize) {
        self.readers[reader]
            .lease_ns
            .store(mono_ns(), Ordering::Relaxed);
    }

    /// 读最新一条（`latest` 语义）。慢读者会跳过中间帧。
    pub fn read_latest(&self, reader: usize, out: &mut [u8]) -> ReadResult {
        if out.len() < self.slot_size {
            return ReadResult::TooSmall;
        }
        let latest = self.latest_seq.load(Ordering::Acquire);
        let slot = &self.readers[reader];

        if slot.cursor.load(Ordering::Relaxed) >= latest {
            return ReadResult::Empty;
        }

        let seq = latest - 1;
        let idx = (seq as usize) & self.mask;

        // seqlock 读侧：校验 → 拷贝 → 复校验。
        let before = self.slot_seq[idx].load(Ordering::Acquire);
        if before & 1 == 1 || (before >> 1) != seq {
            self.torn.fetch_add(1, Ordering::Relaxed);
            slot.cursor.store(latest, Ordering::Release);
            return ReadResult::Torn;
        }

        // SAFETY: 已确认处于稳定态；拷贝期间的覆盖由下面的复校验发现。
        unsafe {
            let buf = &*self.payload.get();
            let base = buf.as_ptr().add(idx * self.slot_size);
            ptr::copy_nonoverlapping(base, out.as_mut_ptr(), self.slot_size);
        }

        let after = self.slot_seq[idx].load(Ordering::Acquire);
        if after != before {
            self.torn.fetch_add(1, Ordering::Relaxed);
            slot.cursor.store(latest, Ordering::Release);
            return ReadResult::Torn;
        }
        slot.cursor.store(latest, Ordering::Release);
        ReadResult::Ok(seq)
    }

    /// 按顺序读下一条（`queue` 语义）。不跳过任何序号。
    pub fn read_next(&self, reader: usize, out: &mut [u8]) -> ReadResult {
        if out.len() < self.slot_size {
            return ReadResult::TooSmall;
        }
        let slot = &self.readers[reader];
        let cur = slot.cursor.load(Ordering::Relaxed);

        if cur >= self.latest_seq.load(Ordering::Acquire) {
            return ReadResult::Empty;
        }
        let idx = (cur as usize) & self.mask;
        let before = self.slot_seq[idx].load(Ordering::Acquire);
        if before & 1 == 1 || (before >> 1) != cur {
            self.torn.fetch_add(1, Ordering::Relaxed);
            slot.cursor.store(cur + 1, Ordering::Release);
            return ReadResult::Torn;
        }
        // SAFETY: 同 read_latest。
        unsafe {
            let buf = &*self.payload.get();
            let base = buf.as_ptr().add(idx * self.slot_size);
            ptr::copy_nonoverlapping(base, out.as_mut_ptr(), self.slot_size);
        }
        let after = self.slot_seq[idx].load(Ordering::Acquire);
        if after != before {
            self.torn.fetch_add(1, Ordering::Relaxed);
            slot.cursor.store(cur + 1, Ordering::Release);
            return ReadResult::Torn;
        }
        slot.cursor.store(cur + 1, Ordering::Release);
        ReadResult::Ok(cur)
    }

    /// 测试钩子：把租约回拨，模拟读者停止心跳。
    #[doc(hidden)]
    pub fn debug_backdate_lease(&self, reader: usize, by: Duration) {
        let now = mono_ns();
        self.readers[reader]
            .lease_ns
            .store(now.saturating_sub(by.as_nanos() as u64), Ordering::Relaxed);
    }
}

fn mono_ns() -> u64 {
    use std::sync::OnceLock;
    static START: OnceLock<Instant> = OnceLock::new();
    let start = START.get_or_init(Instant::now);
    start.elapsed().as_nanos() as u64
}
