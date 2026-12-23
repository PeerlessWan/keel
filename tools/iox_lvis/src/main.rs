//! iceoryx2 单向 L_vis。fork 出订阅进程，发布端按 1 kHz 写入 CLOCK_MONOTONIC
//! 时间戳并 notify，订阅端 Wait/Listener 醒来后算可见延迟 p99。
//! 口径与 Keel `lvis_test --cross` 一致：64 B、1 kHz、notify。
//! 没有 iceoryx2 或服务建不起来时退出 77。

use iceoryx2::prelude::*;
use std::env;
use std::time::{Duration, Instant};

const RATE_HZ: u64 = 1000;
const PERIOD_NS: u64 = 1_000_000_000 / RATE_HZ;

#[repr(C)]
#[derive(Clone, Copy, Debug, ZeroCopySend)]
struct Sample {
    t_ns: u64,
    seq: u64,
    pad: [u8; 48],
}

impl Default for Sample {
    fn default() -> Self {
        Self {
            t_ns: 0,
            seq: 0,
            pad: [0; 48],
        }
    }
}

fn mono_ns() -> u64 {
    let mut ts = libc::timespec {
        tv_sec: 0,
        tv_nsec: 0,
    };
    unsafe {
        libc::clock_gettime(libc::CLOCK_MONOTONIC, &mut ts);
    }
    (ts.tv_sec as u64) * 1_000_000_000 + (ts.tv_nsec as u64)
}

fn percentile(sorted: &[u64], q: f64) -> u64 {
    if sorted.is_empty() {
        return 0;
    }
    let idx = ((sorted.len() as f64 - 1.0) * q).round() as usize;
    sorted[idx.min(sorted.len() - 1)]
}

fn skip(reason: &str) -> ! {
    println!("SKIP need={reason}");
    std::process::exit(77);
}

fn pin_cpu(cpu: usize) {
    unsafe {
        let mut set: libc::cpu_set_t = std::mem::zeroed();
        libc::CPU_ZERO(&mut set);
        libc::CPU_SET(cpu, &mut set);
        libc::sched_setaffinity(0, std::mem::size_of::<libc::cpu_set_t>(), &set);
    }
}

fn env_cpu(name: &str, fallback: usize) -> usize {
    env::var(name)
        .ok()
        .and_then(|v| v.parse::<usize>().ok())
        .unwrap_or(fallback)
}

fn run_subscriber(pubsub_name: &str, event_name: &str, samples_n: usize, warmup: usize, ready_fd: i32) {
    pin_cpu(env_cpu("KEEL_PIN_SUB", 1));
    let node = match NodeBuilder::new().create::<ipc::Service>() {
        Ok(node) => node,
        Err(_) => skip("iceoryx2"),
    };
    let pubsub_service_name = match pubsub_name.try_into() {
        Ok(name) => name,
        Err(_) => skip("iceoryx2"),
    };
    let event_service_name = match event_name.try_into() {
        Ok(name) => name,
        Err(_) => skip("iceoryx2"),
    };
    let service = match node
        .service_builder(&pubsub_service_name)
        .publish_subscribe::<Sample>()
        .history_size(16)
        .subscriber_max_buffer_size(16)
        .enable_safe_overflow(true)
        .open_or_create()
    {
        Ok(service) => service,
        Err(_) => skip("iceoryx2"),
    };
    let event = match node.service_builder(&event_service_name).event().open_or_create() {
        Ok(event) => event,
        Err(_) => skip("iceoryx2"),
    };
    let subscriber = match service.subscriber_builder().create() {
        Ok(subscriber) => subscriber,
        Err(_) => skip("iceoryx2"),
    };
    let listener = match event.listener_builder().create() {
        Ok(listener) => listener,
        Err(_) => skip("iceoryx2"),
    };
    let ready: u8 = 1;
    unsafe {
        libc::write(ready_fd, &ready as *const u8 as *const libc::c_void, 1);
        libc::close(ready_fd);
    }

    let mut lats = Vec::with_capacity(samples_n);
    let deadline = Instant::now() + Duration::from_secs((warmup + samples_n) as u64 / RATE_HZ + 30);
    let mut seen = 0usize;
    while seen < warmup + samples_n && Instant::now() < deadline {
        match listener.timed_wait(|_| {}, Duration::from_millis(200)) {
            Ok(_) => {}
            Err(_) => break,
        }
        loop {
            match subscriber.receive() {
                Ok(Some(got)) => {
                    let now = mono_ns();
                    if seen >= warmup && now >= got.t_ns {
                        lats.push(now - got.t_ns);
                    }
                    seen += 1;
                    if seen >= warmup + samples_n {
                        break;
                    }
                }
                Ok(None) => break,
                Err(_) => break,
            }
        }
    }
    if lats.len() < samples_n {
        skip("iceoryx2-samples");
    }
    lats.sort_unstable();
    let p99 = percentile(&lats, 0.99) as f64 / 1000.0;
    println!(
        "iox_lvis samples={} p99_us={:.3} 口径=one-way-lvis-xproc-notify-1khz",
        lats.len(),
        p99
    );
}

fn run_publisher(pubsub_name: &str, event_name: &str, samples_n: usize, warmup: usize, ready_fd: i32) {
    pin_cpu(env_cpu("KEEL_PIN_PUB", 0));
    let mut ready: u8 = 0;
    let n = unsafe { libc::read(ready_fd, &mut ready as *mut u8 as *mut libc::c_void, 1) };
    unsafe { libc::close(ready_fd) };
    if n != 1 {
        skip("iceoryx2-ready");
    }
    let node = match NodeBuilder::new().create::<ipc::Service>() {
        Ok(node) => node,
        Err(_) => skip("iceoryx2"),
    };
    let pubsub_service_name = match pubsub_name.try_into() {
        Ok(name) => name,
        Err(_) => skip("iceoryx2"),
    };
    let event_service_name = match event_name.try_into() {
        Ok(name) => name,
        Err(_) => skip("iceoryx2"),
    };
    let service = match node
        .service_builder(&pubsub_service_name)
        .publish_subscribe::<Sample>()
        .history_size(16)
        .subscriber_max_buffer_size(16)
        .enable_safe_overflow(true)
        .open_or_create()
    {
        Ok(service) => service,
        Err(_) => skip("iceoryx2"),
    };
    let event = match node.service_builder(&event_service_name).event().open_or_create() {
        Ok(event) => event,
        Err(_) => skip("iceoryx2"),
    };
    let publisher = match service.publisher_builder().create() {
        Ok(publisher) => publisher,
        Err(_) => skip("iceoryx2"),
    };
    let notifier = match event.notifier_builder().create() {
        Ok(notifier) => notifier,
        Err(_) => skip("iceoryx2"),
    };
    let mut next = mono_ns();
    for i in 0..(warmup + samples_n) {
        next += PERIOD_NS;
        let sample = Sample {
            t_ns: mono_ns(),
            seq: i as u64,
            pad: [0; 48],
        };
        let loan = match publisher.loan_uninit() {
            Ok(loan) => loan,
            Err(_) => continue,
        };
        let ready_sample = loan.write_payload(sample);
        let _ = ready_sample.send();
        let _ = notifier.notify();
        while mono_ns() < next {}
    }
}

fn main() {
    let samples_n = env::var("IOX_LVIS_SAMPLES")
        .ok()
        .and_then(|v| v.parse::<usize>().ok())
        .unwrap_or(600000);
    let warmup = 200usize;
    let pid = unsafe { libc::getpid() };
    let pubsub_name = format!("keel/iox_lvis/{pid}");
    let event_name = format!("keel/iox_lvis/{pid}/ev");
    let mut fds = [0; 2];
    if unsafe { libc::pipe(fds.as_mut_ptr()) } != 0 {
        skip("pipe");
    }
    let child = unsafe { libc::fork() };
    if child < 0 {
        skip("fork");
    }
    if child == 0 {
        unsafe { libc::close(fds[0]) };
        run_subscriber(&pubsub_name, &event_name, samples_n, warmup, fds[1]);
        unsafe { libc::_exit(0) };
    }
    unsafe { libc::close(fds[1]) };
    run_publisher(&pubsub_name, &event_name, samples_n, warmup, fds[0]);
    let mut status = 0;
    unsafe {
        libc::waitpid(child, &mut status, 0);
    }
    if libc::WIFEXITED(status) {
        std::process::exit(libc::WEXITSTATUS(status));
    }
    std::process::exit(1);
}
