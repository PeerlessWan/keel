//! 运行时 C ABI。链接 `keel_c`。覆盖 publish/subscribe、loan/borrow、runtime、param。

use std::os::raw::{c_char, c_int, c_void};
use std::ptr;

#[link(name = "keel_c")]
extern "C" {
    pub fn keel_abi_version() -> u32;
    pub fn keel_strerror(code: c_int) -> *const c_char;
    pub fn keel_publisher_create(
        name: *const c_char,
        payload_bytes: usize,
        depth: usize,
        delivery: c_int,
        out: *mut *mut c_void,
    ) -> c_int;
    pub fn keel_publish(publisher: *mut c_void, data: *const c_void, len: usize) -> c_int;
    pub fn keel_publisher_destroy(publisher: *mut c_void);
    pub fn keel_publisher_loan(
        publisher: *mut c_void,
        size: usize,
        data: *mut *mut c_void,
        capacity: *mut usize,
        out: *mut *mut c_void,
    ) -> c_int;
    pub fn keel_loan_commit(loan: *mut c_void) -> c_int;
    pub fn keel_loan_discard(loan: *mut c_void);
    pub fn keel_subscriber_open(
        name: *const c_char,
        payload_bytes: usize,
        depth: usize,
        delivery: c_int,
        out: *mut *mut c_void,
    ) -> c_int;
    pub fn keel_subscribe(
        subscriber: *mut c_void,
        out: *mut c_void,
        out_len: usize,
        seq: *mut u64,
    ) -> c_int;
    pub fn keel_subscriber_borrow(
        subscriber: *mut c_void,
        data: *mut *const c_void,
        len: *mut usize,
        seq: *mut u64,
    ) -> c_int;
    pub fn keel_subscriber_release(subscriber: *mut c_void);
    pub fn keel_subscriber_destroy(subscriber: *mut c_void);
    pub fn keel_subscriber_wait(subscriber: *mut c_void, timeout_ns: u64) -> c_int;
    pub fn keel_channel_options_init(options: *mut KeelChannelOptions);
    pub fn keel_publisher_create_v2(
        options: *const KeelChannelOptions,
        out: *mut *mut c_void,
    ) -> c_int;
    pub fn keel_subscriber_open_v2(
        options: *const KeelChannelOptions,
        out: *mut *mut c_void,
    ) -> c_int;
}

#[repr(C)]
pub struct KeelChannelOptions {
    pub struct_size: usize,
    pub name: *const c_char,
    pub payload_bytes: usize,
    pub depth: usize,
    pub max_subscribers: usize,
    pub delivery: c_int,
    pub lease_timeout_ns: u64,
    pub header: c_int,
    pub notify: c_int,
    pub auth: c_int,
    pub integrity: c_int,
    pub encrypt: c_int,
    pub auth_key: *const c_void,
    pub auth_key_size: usize,
    pub encrypt_key: *const c_void,
    pub encrypt_key_size: usize,
}

#[link(name = "keel_c")]
extern "C" {
    pub fn keel_scheduler_create(count: usize, out: *mut *mut c_void) -> c_int;
    pub fn keel_scheduler_configure(
        scheduler: *mut c_void,
        index: usize,
        name: *const c_char,
        rate_hz: f64,
        core: c_int,
        priority: c_int,
        budget_ns: u64,
    ) -> c_int;
    pub fn keel_scheduler_set_component(
        scheduler: *mut c_void,
        index: usize,
        func: extern "C" fn(*mut c_void) -> c_int,
        user: *mut c_void,
    ) -> c_int;
    pub fn keel_scheduler_start(scheduler: *mut c_void) -> c_int;
    pub fn keel_scheduler_stop(scheduler: *mut c_void) -> c_int;
    pub fn keel_scheduler_destroy(scheduler: *mut c_void);
}

#[link(name = "keel_c")]
extern "C" {
    pub fn keel_paramset_create(name: *const c_char, out: *mut *mut c_void) -> c_int;
    pub fn keel_paramset_declare(set: *mut c_void, key: *const c_char, default_value: f64) -> c_int;
    pub fn keel_paramset_get(set: *mut c_void, key: *const c_char, fallback: f64, out: *mut f64)
        -> c_int;
    pub fn keel_paramset_destroy(set: *mut c_void);
}

pub struct Publisher {
    raw: *mut c_void,
    payload_bytes: usize,
}
pub struct Subscriber(*mut c_void);
pub struct ParamSet(*mut c_void);
pub struct Scheduler(*mut c_void);

impl Scheduler {
    pub fn create(count: usize) -> Result<Self, c_int> {
        let mut raw = ptr::null_mut();
        let rc = unsafe { keel_scheduler_create(count, &mut raw) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(Scheduler(raw))
    }

    pub fn configure(&self, index: usize, name: &str, rate_hz: f64) -> Result<(), c_int> {
        let c_name = std::ffi::CString::new(name).map_err(|_| -1)?;
        let rc = unsafe {
            keel_scheduler_configure(self.0, index, c_name.as_ptr(), rate_hz, -1, 0, 0)
        };
        if rc != 0 {
            return Err(rc);
        }
        Ok(())
    }

    pub fn set_component(
        &self,
        index: usize,
        func: extern "C" fn(*mut c_void) -> c_int,
        user: *mut c_void,
    ) -> Result<(), c_int> {
        let rc = unsafe { keel_scheduler_set_component(self.0, index, func, user) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(())
    }

    pub fn start(&self) -> Result<(), c_int> {
        let rc = unsafe { keel_scheduler_start(self.0) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(())
    }

    pub fn stop(&self) -> Result<(), c_int> {
        let rc = unsafe { keel_scheduler_stop(self.0) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(())
    }
}

impl Drop for Scheduler {
    fn drop(&mut self) {
        unsafe { keel_scheduler_destroy(self.0) }
    }
}

impl Publisher {
    pub fn create(name: &str, payload_bytes: usize) -> Result<Self, c_int> {
        Self::create_with(
            name,
            payload_bytes,
            4,
            1,
            0,
            0,
            0,
            0,
            ptr::null(),
            0,
            ptr::null(),
            0,
        )
    }

    pub fn create_with(
        name: &str,
        payload_bytes: usize,
        depth: usize,
        delivery: c_int,
        notify: c_int,
        auth: c_int,
        integrity: c_int,
        encrypt: c_int,
        auth_key: *const c_void,
        auth_key_size: usize,
        encrypt_key: *const c_void,
        encrypt_key_size: usize,
    ) -> Result<Self, c_int> {
        let mut raw = ptr::null_mut();
        let c_name = std::ffi::CString::new(name).map_err(|_| -1)?;
        let rc = if notify == 0
            && auth == 0
            && integrity == 0
            && encrypt == 0
            && auth_key.is_null()
            && encrypt_key.is_null()
        {
            unsafe { keel_publisher_create(c_name.as_ptr(), payload_bytes, depth, delivery, &mut raw) }
        } else {
            let mut opts = KeelChannelOptions {
                struct_size: 0,
                name: ptr::null(),
                payload_bytes: 0,
                depth: 0,
                max_subscribers: 0,
                delivery: 0,
                lease_timeout_ns: 0,
                header: 0,
                notify: 0,
                auth: 0,
                integrity: 0,
                encrypt: 0,
                auth_key: ptr::null(),
                auth_key_size: 0,
                encrypt_key: ptr::null(),
                encrypt_key_size: 0,
            };
            unsafe { keel_channel_options_init(&mut opts) };
            opts.name = c_name.as_ptr();
            opts.payload_bytes = payload_bytes;
            opts.depth = depth;
            opts.delivery = delivery;
            opts.notify = notify;
            opts.auth = auth;
            opts.integrity = integrity;
            opts.encrypt = encrypt;
            opts.auth_key = auth_key;
            opts.auth_key_size = auth_key_size;
            opts.encrypt_key = encrypt_key;
            opts.encrypt_key_size = encrypt_key_size;
            unsafe { keel_publisher_create_v2(&opts, &mut raw) }
        };
        if rc != 0 {
            return Err(rc);
        }
        Ok(Publisher {
            raw,
            payload_bytes,
        })
    }

    pub fn publish(&self, bytes: &[u8]) -> Result<(), c_int> {
        if bytes.len() > self.payload_bytes {
            return Err(-1);
        }
        let mut padded;
        let frame = if bytes.len() == self.payload_bytes {
            bytes
        } else {
            padded = vec![0u8; self.payload_bytes];
            padded[..bytes.len()].copy_from_slice(bytes);
            padded.as_slice()
        };
        let rc = unsafe { keel_publish(self.raw, frame.as_ptr() as *const c_void, frame.len()) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(())
    }

    pub fn loan(&self, size: usize) -> Result<(*mut u8, usize, *mut c_void), c_int> {
        let mut data = ptr::null_mut();
        let mut capacity = 0usize;
        let mut loan = ptr::null_mut();
        let rc =
            unsafe { keel_publisher_loan(self.raw, size, &mut data, &mut capacity, &mut loan) };
        if rc != 0 {
            return Err(rc);
        }
        Ok((data as *mut u8, capacity, loan))
    }

    pub fn commit_loan(loan: *mut c_void) -> Result<(), c_int> {
        let rc = unsafe { keel_loan_commit(loan) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(())
    }
}

impl Drop for Publisher {
    fn drop(&mut self) {
        unsafe { keel_publisher_destroy(self.raw) }
    }
}

impl Subscriber {
    pub fn open(name: &str, payload_bytes: usize) -> Result<Self, c_int> {
        Self::open_with(name, payload_bytes, 4, 1, 0, 0, 0, 0, ptr::null(), 0, ptr::null(), 0)
    }

    pub fn open_with(
        name: &str,
        payload_bytes: usize,
        depth: usize,
        delivery: c_int,
        notify: c_int,
        auth: c_int,
        integrity: c_int,
        encrypt: c_int,
        auth_key: *const c_void,
        auth_key_size: usize,
        encrypt_key: *const c_void,
        encrypt_key_size: usize,
    ) -> Result<Self, c_int> {
        let mut raw = ptr::null_mut();
        let c_name = std::ffi::CString::new(name).map_err(|_| -1)?;
        let rc = if notify == 0
            && auth == 0
            && integrity == 0
            && encrypt == 0
            && auth_key.is_null()
            && encrypt_key.is_null()
        {
            unsafe { keel_subscriber_open(c_name.as_ptr(), payload_bytes, depth, delivery, &mut raw) }
        } else {
            let mut opts = KeelChannelOptions {
                struct_size: 0,
                name: ptr::null(),
                payload_bytes: 0,
                depth: 0,
                max_subscribers: 0,
                delivery: 0,
                lease_timeout_ns: 0,
                header: 0,
                notify: 0,
                auth: 0,
                integrity: 0,
                encrypt: 0,
                auth_key: ptr::null(),
                auth_key_size: 0,
                encrypt_key: ptr::null(),
                encrypt_key_size: 0,
            };
            unsafe { keel_channel_options_init(&mut opts) };
            opts.name = c_name.as_ptr();
            opts.payload_bytes = payload_bytes;
            opts.depth = depth;
            opts.delivery = delivery;
            opts.notify = notify;
            opts.auth = auth;
            opts.integrity = integrity;
            opts.encrypt = encrypt;
            opts.auth_key = auth_key;
            opts.auth_key_size = auth_key_size;
            opts.encrypt_key = encrypt_key;
            opts.encrypt_key_size = encrypt_key_size;
            unsafe { keel_subscriber_open_v2(&opts, &mut raw) }
        };
        if rc != 0 {
            return Err(rc);
        }
        Ok(Subscriber(raw))
    }

    pub fn wait(&self, timeout_ns: u64) -> Result<(), c_int> {
        let rc = unsafe { keel_subscriber_wait(self.0, timeout_ns) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(())
    }

    pub fn read_frame(&self, buf: &mut [u8]) -> Result<u64, c_int> {
        let mut seq = 0u64;
        let rc = unsafe {
            keel_subscribe(self.0, buf.as_mut_ptr() as *mut c_void, buf.len(), &mut seq)
        };
        if rc < 0 {
            return Err(rc);
        }
        Ok(seq)
    }

    pub fn borrow(&self) -> Result<(*const u8, usize, u64), c_int> {
        let mut data = ptr::null();
        let mut len = 0usize;
        let mut seq = 0u64;
        let rc = unsafe { keel_subscriber_borrow(self.0, &mut data, &mut len, &mut seq) };
        if rc < 0 {
            return Err(rc);
        }
        Ok((data as *const u8, len, seq))
    }

    pub fn release(&self) {
        unsafe { keel_subscriber_release(self.0) }
    }
}

impl Drop for Subscriber {
    fn drop(&mut self) {
        unsafe { keel_subscriber_destroy(self.0) }
    }
}

impl ParamSet {
    pub fn create(name: &str) -> Result<Self, c_int> {
        let mut raw = ptr::null_mut();
        let c_name = std::ffi::CString::new(name).map_err(|_| -1)?;
        let rc = unsafe { keel_paramset_create(c_name.as_ptr(), &mut raw) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(ParamSet(raw))
    }

    pub fn declare(&self, key: &str, default_value: f64) -> Result<(), c_int> {
        let c_key = std::ffi::CString::new(key).map_err(|_| -1)?;
        let rc = unsafe { keel_paramset_declare(self.0, c_key.as_ptr(), default_value) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(())
    }

    pub fn get(&self, key: &str, fallback: f64) -> Result<f64, c_int> {
        let c_key = std::ffi::CString::new(key).map_err(|_| -1)?;
        let mut out = 0.0;
        let rc = unsafe { keel_paramset_get(self.0, c_key.as_ptr(), fallback, &mut out) };
        if rc != 0 {
            return Err(rc);
        }
        Ok(out)
    }
}

impl Drop for ParamSet {
    fn drop(&mut self) {
        unsafe { keel_paramset_destroy(self.0) }
    }
}

pub fn abi_version() -> u32 {
    unsafe { keel_abi_version() }
}
