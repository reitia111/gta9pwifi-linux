// SPDX-License-Identifier: GPL-2.0
//! Fast charging for the CX25890H charger and the CPS8851 USB PD chip of the Galaxy Tab A9+.
//!
//! All decisions are made here: the talk with the charger (`fc_pd`), every step from 5 V to 9 V and back, the limits and the
//! heat control (`fc_charge`). cx25890h_main.c does what only C can do in a kernel without Rust support: it calls the kernel.
//! It hands over a table of functions (`Ops`) and calls the functions at the end of this file.
//!
//! There is no unsafe block here, and no code that can panic: the build fails if the object needs a panic function. Sums cannot
//! overflow, because every reading is limited to a sensible range on the way in; the tests on the PC run with overflow checks.
//!
//! The state is shared with C and with the interrupt thread. So each field is an atomic, which is what READ_ONCE() and
//! WRITE_ONCE() are in C, and nothing here holds an exclusive reference to it.
#![no_std]
#![deny(unsafe_code)]
#![allow(clippy::missing_safety_doc)]

#[cfg(host)]
extern crate std;

mod fc_charge;
mod fc_pd;

use core::ffi::{CStr, c_char, c_void};
use core::mem::{offset_of, size_of};
use core::sync::atomic::{AtomicBool, AtomicI32, AtomicI64, AtomicPtr, Ordering::Relaxed};

#[repr(transparent)]
pub struct Int(AtomicI32);
#[repr(transparent)]
pub struct Long(AtomicI64);
#[repr(transparent)]
pub struct Flag(AtomicBool);
#[repr(transparent)]
pub struct Text(AtomicPtr<c_char>);

impl Int {
    pub fn get(&self) -> i32 {
        self.0.load(Relaxed)
    }
    pub fn set(&self, v: i32) {
        self.0.store(v, Relaxed)
    }
    /// For counters that may go round.
    pub fn add(&self, v: i32) -> i32 {
        let sum = self.get().wrapping_add(v);
        self.set(sum);
        sum
    }
}

impl Long {
    pub fn get(&self) -> i64 {
        self.0.load(Relaxed)
    }
    pub fn set(&self, v: i64) {
        self.0.store(v, Relaxed)
    }
}

impl Flag {
    pub fn get(&self) -> bool {
        self.0.load(Relaxed)
    }
    pub fn set(&self, v: bool) {
        self.0.store(v, Relaxed)
    }
}

impl Text {
    pub fn set(&self, v: &'static CStr) {
        self.0.store(v.as_ptr().cast_mut(), Relaxed)
    }
}

/// The talk with the charger. `struct fc_pd` in fc.h.
#[repr(C)]
pub struct Pd {
    /// What to ask for when offers arrive.
    pub want_mv: Int,
    /// Asked for, waiting for the charger.
    pub ask_mv: Int,
    pub ask_ma: Int,
    /// Agreed and confirmed, 0 = nothing yet.
    pub mv: Int,
    pub ma: Int,
    pub tx_id: Int,
    pub rx_id: Int,
    pub rp: Int,
    pub resets: Int,
    pub idle: Int,
    pub errors: Int,
    pub offers: Int,
    pub offer: [Int; 7],
    pub open: Flag,
    pub attached: Flag,
    /// The cable was away since the last request for 9 V.
    pub detached: Flag,
    /// We opened the CC pins ourselves.
    pub cut: Flag,
    /// The interrupt line does not work.
    pub polling: Flag,
    /// No answer about the last message yet.
    pub sending: Flag,
    /// The last request.
    pub refused: Flag,
    pub accepted: Flag,
    /// Nobody confirmed the last message.
    pub failed: Flag,
}

/// `struct cx_fast` in fc.h.
#[repr(C)]
pub struct Fast {
    pub why: Text,
    pub step: Text,
    /// Seconds since the start of the system, sleep included.
    pub plugged: Long,
    pub retry_at: Long,
    pub blocked: Long,
    pub started: Long,
    pub polled: Long,
    pub changed: Long,
    pub board_changed: Long,
    pub care_until: Long,
    /// The chip reports no power (`low`) since then, in ms.
    pub low_since: Long,
    /// Short attempts in a row that ended without power, and with a pulled cable.
    pub lost: Int,
    pub pulled: Int,
    /// Counts plugging and unplugging.
    pub plug: Int,
    pub started_plug: Int,
    /// Register values.
    pub old_iin: Int,
    pub old_ichg: Int,
    pub old_vindpm: Int,
    /// mA. The least is what the tablet gets at 5 V.
    pub iin: Int,
    pub ichg: Int,
    pub iin_max: Int,
    pub ichg_max: Int,
    pub iin_min: Int,
    pub ichg_min: Int,
    /// 0.001 C: board now, board a minute ago, processor, where the current begins to fall.
    pub avg: Int,
    pub slow: Int,
    pub soc: Int,
    pub target: Int,
    /// 0 = as at 5 V, 1000 = all the charger and the battery may give; `set` = in use.
    pub level: Int,
    pub set: Int,
    pub no_reading: Int,
    pub nearly_full: Int,
    /// Last readings.
    pub temp: Int,
    pub uv: Int,
    pub ua: Int,
    pub board: Int,
    pub vbus: Int,
    pub ichgr: Int,
    pub dpm: Int,
    pub kind: Int,
    pub trace_last: Int,
    pub pd: Pd,
    /// Settings are changed.
    pub active: Flag,
    /// 9 V was asked for.
    pub asked: Flag,
    /// 9 V confirmed.
    pub on: Flag,
    /// Going back failed, try again.
    pub dirty: Flag,
    /// Not again before the next plug.
    pub tried: Flag,
    /// Not again before the module is loaded again.
    pub tripped: Flag,
    pub abort: Flag,
    /// An attempt is running, the power status means nothing to others now.
    pub quiet: Flag,
    /// Power was lost during the attempt.
    pub gone: Flag,
    /// No power for a moment since the detection.
    pub gap: Flag,
    /// Until the cable is pulled.
    pub no_watchdog: Flag,
    /// Look after the input limit for a while.
    pub care: Flag,
    pub low: Flag,
    /// How this attempt asks: Quick Charge or USB PD.
    pub qc: Flag,
    pub screen: Flag,
}

// The same numbers are checked in fc.h.
const _: () = {
    assert!(size_of::<Pd>() == 88 && offset_of!(Pd, offer) == 48 && offset_of!(Pd, failed) == 84);
    assert!(size_of::<Fast>() == 312 && offset_of!(Fast, lost) == 88 && offset_of!(Fast, set) == 160);
    assert!(offset_of!(Fast, pd) == 208 && offset_of!(Fast, active) == 296 && offset_of!(Fast, screen) == 310);
};

/// The battery gauge: 0.1 C, uV, uA into the battery.
#[repr(C)]
#[derive(Default, Clone, Copy)]
pub struct Gauge {
    pub temp: i32,
    pub uv: i32,
    pub ua: i32,
}

/// What C knows. `enum fc_param`.
#[repr(u32)]
pub enum Param {
    Fast,
    FastS,
    Look,
    Qc,
    TestTemp,
    Arm,
    Stopped,
    Online,
    Screen,
}

/// `enum fc_pd_hw`
#[repr(u32)]
pub enum PdHw {
    /// Takes the I2C address.
    Open,
    /// Sets up the interrupt line. 1 if it is stuck.
    Line,
    /// Logs why the line is of no use.
    Stuck,
    /// Asks the chip every few ms from now on.
    Poll,
    /// No interrupt and no asking any more.
    Quiet,
    Close,
}

/// `enum fc_usb`
#[repr(u32)]
pub enum Usb {
    /// 1 if a computer has talked to the tablet, below 0 if there is no USB port.
    Host,
    Detach,
    /// The same as Host, for the detached port.
    DetachedHost,
    Attach,
}

/// `enum fc_log`
#[repr(u32)]
pub enum Log {
    Looking,
    Detected,
    Trace,
    On,
    Ended,
    Stuck5V,
    Back,
    HardReset,
    Cut,
    NoLimit,
    Offers,
}

/// `enum fc_trace`
#[repr(u32)]
pub enum Trace {
    Begin,
    Status,
    Mv,
    Limit,
    Detect,
    Greeting,
    Reset,
    Ask,
}

/// `struct fc_ops`: the kernel, as far as it is needed here. Values below 0 are errors.
#[repr(C)]
pub struct Ops {
    ctx: *mut c_void,
    read: extern "C" fn(*mut c_void, u32) -> i32,
    update: extern "C" fn(*mut c_void, u32, u32, u32) -> i32,
    feed: extern "C" fn(*mut c_void) -> i32,
    idle_watchdog: extern "C" fn(*mut c_void) -> i32,
    pd_read: extern "C" fn(*mut c_void, u32, u32) -> i32,
    pd_write: extern "C" fn(*mut c_void, u32, u32, u32) -> i32,
    pd_read_block: extern "C" fn(*mut c_void, u32, &mut [u8; 28], u32) -> i32,
    pd_write_block: extern "C" fn(*mut c_void, u32, &[u8; 16], u32) -> i32,
    pd_lock: extern "C" fn(*mut c_void),
    pd_unlock: extern "C" fn(*mut c_void),
    pd_hw: extern "C" fn(*mut c_void, PdHw) -> i32,
    usb: extern "C" fn(*mut c_void, Usb) -> i32,
    sleep: extern "C" fn(*mut c_void, u32),
    now_ms: extern "C" fn(*mut c_void) -> i64,
    boot_s: extern "C" fn(*mut c_void) -> i64,
    gauge: extern "C" fn(*mut c_void, &mut Gauge) -> i32,
    zone: extern "C" fn(*mut c_void, u32, &mut i32) -> i32,
    param: extern "C" fn(*mut c_void, Param) -> i32,
    check_power: extern "C" fn(*mut c_void),
    log: extern "C" fn(*mut c_void, Log, i32),
    trace: extern "C" fn(*mut c_void, Trace, i32),
}

pub type Res<T> = Result<T, i32>;
pub const EIO: i32 = -5;
pub const ENOENT: i32 = -2;
pub const ERANGE: i32 = -34;
pub const ETIMEDOUT: i32 = -110;

fn done(ret: i32) -> Res<()> {
    if ret == 0 { Ok(()) } else { Err(ret) }
}

fn value(ret: i32) -> Res<i32> {
    if ret < 0 { Err(ret) } else { Ok(ret) }
}

impl Ops {
    pub fn read(&self, reg: u32) -> Res<i32> {
        value((self.read)(self.ctx, reg))
    }
    pub fn update(&self, reg: u32, mask: i32, bits: i32) -> Res<()> {
        done((self.update)(self.ctx, reg, mask as u32, bits as u32))
    }
    /// Writes until the chip shows it, three times at most.
    pub fn set(&self, reg: u32, mask: i32, bits: i32) -> Res<()> {
        let mut err = EIO;
        for _ in 0..3 {
            match self.update(reg, mask, bits).and_then(|()| self.read(reg)) {
                Ok(val) if val & mask == bits => return Ok(()),
                Ok(_) => err = EIO,
                Err(e) => err = e,
            }
        }
        Err(err)
    }
    pub fn feed(&self) -> Res<()> {
        done((self.feed)(self.ctx))
    }
    pub fn idle_watchdog(&self) -> Res<()> {
        done((self.idle_watchdog)(self.ctx))
    }
    pub fn pd_get(&self, reg: u32) -> Res<i32> {
        value((self.pd_read)(self.ctx, reg, 1))
    }
    pub fn pd_get16(&self, reg: u32) -> Res<i32> {
        value((self.pd_read)(self.ctx, reg, 2))
    }
    pub fn pd_put(&self, reg: u32, val: i32) -> Res<()> {
        done((self.pd_write)(self.ctx, reg, val as u32, 1))
    }
    pub fn pd_put16(&self, reg: u32, val: i32) -> Res<()> {
        done((self.pd_write)(self.ctx, reg, val as u32, 2))
    }
    /// `len` is 28 at most.
    pub fn pd_get_block(&self, reg: u32, buf: &mut [u8; 28], len: u32) -> Res<()> {
        let len = len.min(28);
        match (self.pd_read_block)(self.ctx, reg, buf, len) {
            n if n < 0 => Err(n),
            n if n as u32 != len => Err(EIO),
            _ => Ok(()),
        }
    }
    pub fn pd_put_block(&self, reg: u32, buf: &[u8; 16], len: u32) -> Res<()> {
        done((self.pd_write_block)(self.ctx, reg, buf, len.min(16)))
    }
    /// The PD chip and `Pd` belong to one thread at a time.
    pub fn pd_locked<T>(&self, f: impl FnOnce() -> T) -> T {
        (self.pd_lock)(self.ctx);
        let ret = f();
        (self.pd_unlock)(self.ctx);
        ret
    }
    pub fn pd_hw(&self, what: PdHw) -> i32 {
        (self.pd_hw)(self.ctx, what)
    }
    pub fn usb(&self, what: Usb) -> i32 {
        (self.usb)(self.ctx, what)
    }
    pub fn sleep(&self, ms: u32) {
        (self.sleep)(self.ctx, ms)
    }
    pub fn now_ms(&self) -> i64 {
        (self.now_ms)(self.ctx)
    }
    pub fn boot_s(&self) -> i64 {
        (self.boot_s)(self.ctx)
    }
    /// Limited to 200 C, 10 V and 20 A either way.
    pub fn gauge(&self) -> Option<Gauge> {
        let mut g = Gauge::default();
        if (self.gauge)(self.ctx, &mut g) != 0 {
            return None;
        }
        Some(Gauge {
            temp: g.temp.clamp(-2000, 2000),
            uv: g.uv.clamp(-10_000_000, 10_000_000),
            ua: g.ua.clamp(-20_000_000, 20_000_000),
        })
    }
    /// In 0.001 C, limited to 200 C either way.
    pub fn zone(&self, which: u32) -> Option<i32> {
        let mut mc = 0;
        if (self.zone)(self.ctx, which, &mut mc) != 0 {
            return None;
        }
        Some(mc.clamp(-200_000, 200_000))
    }
    pub fn param(&self, what: Param) -> i32 {
        (self.param)(self.ctx, what)
    }
    pub fn is(&self, what: Param) -> bool {
        self.param(what) != 0
    }
    pub fn check_power(&self) {
        (self.check_power)(self.ctx)
    }
    pub fn log(&self, what: Log, val: i32) {
        (self.log)(self.ctx, what, val)
    }
    pub fn trace(&self, what: Trace, val: i32) {
        (self.trace)(self.ctx, what, val)
    }
}

/// The functions for C. "unsafe" is only the promise that no other function in the kernel has the same name.
#[allow(unsafe_code)]
mod ffi {
    use super::{Fast, Ops, fc_charge, fc_pd};

    /// Starts or checks fast charging. Returns true if it wants to be called again in a second.
    #[unsafe(no_mangle)]
    extern "C" fn fc_work(f: &Fast, io: &Ops) -> bool {
        fc_charge::work(f, io)
    }

    /// Every ten seconds. Returns true if fc_work() is to run now.
    #[unsafe(no_mangle)]
    extern "C" fn fc_poll(f: &Fast, io: &Ops) -> bool {
        fc_charge::poll(f, io)
    }

    /// For sleep and, with `last`, for unloading. Returns 0 if the charger is back at 5 V.
    #[unsafe(no_mangle)]
    extern "C" fn fc_stop(f: &Fast, io: &Ops, last: bool) -> i32 {
        fc_charge::stop(f, io, last)
    }

    /// Lets go of the PD chip and the USB port, whatever state they are in.
    #[unsafe(no_mangle)]
    extern "C" fn fc_close(f: &Fast, io: &Ops) {
        fc_charge::close(f, io)
    }

    #[unsafe(no_mangle)]
    extern "C" fn fc_new_plug(f: &Fast, io: &Ops) {
        fc_charge::new_plug(f, io)
    }

    /// The PD chip's interrupt. Returns true if the line is stuck and must be switched off.
    #[unsafe(no_mangle)]
    extern "C" fn fc_pd_interrupt(f: &Fast, io: &Ops) -> bool {
        io.pd_locked(|| fc_pd::interrupt(&f.pd, io))
    }

    #[unsafe(no_mangle)]
    extern "C" fn fc_pd_poll(f: &Fast, io: &Ops) {
        io.pd_locked(|| _ = fc_pd::service(&f.pd, io))
    }
}
