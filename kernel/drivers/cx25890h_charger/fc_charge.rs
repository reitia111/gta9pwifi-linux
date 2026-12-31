// SPDX-License-Identifier: GPL-2.0
//! Fast charging, off by default (fast=0).
//!
//! Asks a wall charger for 9 V, by USB PD (`fc_pd`) or with fast_qc=1 by the Quick Charge 2.0 handshake, the way Samsung's
//! kernel does it: the charger chip puts small voltages on the two USB data lines. Every step can end the attempt, and
//! everything ends in `end()`, which goes back to 5 V and puts the old settings back. While it runs, the chip's watchdog is
//! set to 40 s: if Linux hangs, the chip should drop the data lines and the currents by itself. A USB PD charger stays at 9 V
//! then, until the cable is pulled.
//!
//! A computer is never asked. Its port is recognised before anything is put on the data lines: by the chip's own answer, by a
//! USB host talking to the tablet, and by a second detection without the tablet's own pull-up on the line.

use crate::fc_pd::{self as pd, FAST_MV};
use crate::{ERANGE, ETIMEDOUT, Fast, Gauge, Log, Ops, Param, Res, Trace, Usb};
use core::ffi::CStr;

const REG_INPUT: u32 = 0x00;
/// 100 mA + 50 mA * code
const IINLIM_MASK: i32 = 0x3f;
const REG_ADC: u32 = 0x02;
const CONV_START: i32 = 1 << 7;
const CONV_RATE: i32 = 1 << 6;
const ICO_EN: i32 = 1 << 4;
const HVDCP_EN: i32 = 1 << 3;
const FORCE_DPDM: i32 = 1 << 1;
const REG_ICHG: u32 = 0x04;
/// 64 mA * code
const ICHG_MASK: i32 = 0x7f;
const REG_TIMER: u32 = 0x07;
const WATCHDOG_MASK: i32 = 0x30;
const WATCHDOG_40S: i32 = 0x10;
const REG_STATUS: u32 = 0x0b;
const POWER_GOOD: i32 = 1 << 2;
const CHRG_MASK: i32 = 0x18;
const CHRG_DONE: i32 = 0x18;
const REG_FAULT: u32 = 0x0c;
/// The battery sensor bits of the fault register are always set here, and Samsung ignores them too.
const FAULT_STOP: i32 = 0xb8;
const REG_VINDPM: u32 = 0x0d;
const FORCE_VINDPM: i32 = 1 << 7;
const REG_BATV: u32 = 0x0e;
const THERM_STAT: i32 = 1 << 7;
const REG_SYSV: u32 = 0x0f;
const ACOV0: i32 = 1 << 7;
const REG_TSPCT: u32 = 0x10;
const ACOV1: i32 = 1 << 7;
const REG_VBUSV: u32 = 0x11;
/// There is a voltage at the plug.
const VBUS_GD: i32 = 1 << 7;
const REG_ICHGR: u32 = 0x12;
const REG_DPM: u32 = 0x13;
const VDPM_STAT: i32 = 1 << 7;
const IDPM_LIM: i32 = 0x3f;
const REG_DPDM: u32 = 0x15;

/// Wall charger, data lines joined.
const TYPE_DCP: i32 = 3;
const TYPE_AHVDCP: i32 = 4;
const TYPE_NONSTANDARD: i32 = 6;

// Both fields in one write, so that no other voltage is asked for in between. Values from Samsung's kernel.
const DPDM_MASK: i32 = 0xfc;
const DPDM_OFF: i32 = 0x00;
/// D+ 0, D- 0: ends the handshake.
const DPDM_ZERO: i32 = 0x24;
/// D+ 0.6 V, D- open.
const DPDM_HELLO: i32 = 0x40;
/// D+ 0.6 V, D- 0.
const DPDM_5V: i32 = 0x44;
/// D+ 2.7 V, D- 0.6 V.
const DPDM_9V: i32 = 0xa8;

/// 4400 mV
const VINDPM_5V: i32 = 18;
/// 8300 mV, Samsung's value.
const VINDPM_9V: i32 = FORCE_VINDPM | 57;

/// Samsung, 9 V charger.
const IIN_MA: i32 = 1700;
/// Any wall charger at 5 V. The chip takes less by itself if the charger is weak.
const IIN_PLUG: i32 = 2000;
/// While a USB PD charger changes its voltage.
const IIN_WAIT: i32 = 250;
/// Samsung, battery at 12 to 45 degrees.
const ICHG_MA: i32 = 3000;
const IIN_START: i32 = 500;
const IIN_STEP: i32 = 200;
const ICHG_STEP: i32 = 256;
const IIN_LESS: i32 = 100;
/// For the few seconds without a battery temperature.
const ICHG_BLIND: i32 = 1000;

// Seconds.
const LATE_S: i64 = 15;
const FROZEN_S: i64 = 120;
/// A computer has said hello by then.
const PLUGGED_S: i64 = 10;
const RETRY_S: i64 = 300;
const LOST_S: i64 = 60;
const HOUR_S: i64 = 3600;
/// A cable is not pulled that often within LOST_S after the start: a bad plug.
const PULLED_MAX: i32 = 6;
/// Leave the start of the system alone.
const BOOT_S: i64 = 90;
const CARE_S: i64 = 120;

const TEMP_MIN: i32 = 150;
const TEMP_MAX: i32 = 400;
const TEMP_STAY_MIN: i32 = 120;
const TEMP_STAY_MAX: i32 = 450;
const VBAT_START_UV: i32 = 4_150_000;
const VBAT_MAX_UV: i32 = 4_250_000;
const NEARLY_FULL_S: i32 = 30;
const BOARD_START: i32 = 42_000;
const BOARD_MAX: i32 = 47_000;
/// The sensor's last digits always move.
const BOARD_FROZEN_S: i64 = 300;

// How much of the extra power is used depends on heat only, not on a table. All of it below the target, less and less above,
// none of it HEAT_BAND higher: then the tablet charges as it does at 5 V. The hand feels the back while the screen is on, so
// the target is lower then. The board's sensor sits in the power chip, which is warmer than the back. In 0.001 C.
const HEAT_SCREEN_ON: i32 = 41_000;
const HEAT_SCREEN_OFF: i32 = 43_000;
const HEAT_BAND: i32 = 3000;
/// Per second, so that the screen causes no jump.
const HEAT_TARGET_STEP: i32 = 50;
/// The battery, in 0.1 C. Fast charging ends at 45 C.
const HEAT_BATTERY: i32 = 400;
const HEAT_BATTERY_BAND: i32 = 30;
/// The processor slows down from 90 C. Charging gives way before that.
const HEAT_SOC: i32 = 75_000;
const HEAT_SOC_BAND: i32 = 10_000;
/// A board this much colder than the processor's coolest corner is a wrong reading.
const HEAT_SOC_APART: i32 = 25_000;
const HEAT_BATTERY_APART: i32 = 5000;
/// Per second: from nothing to everything in 100 s, and back in 20 s.
const HEAT_UP: i32 = 10;
const HEAT_DOWN: i32 = 50;
/// Smaller changes are not worth a write.
const HEAT_SMALL: i32 = 50;

/// `cx_zones` in cx25890h_main.c: the board, the processor's coolest corner, then its hot parts.
const ZONE_BOARD: u32 = 0;
const ZONE_COOL: u32 = 1;
const ZONES_SOC: core::ops::Range<u32> = 2..8;

// The chip reports "no power" while it finds out what is plugged in, seen on the tablet for more than 150 ms. Samsung's driver
// also reads the type only when power good comes back. BC 1.2 allows 900 ms for the first part of that detection alone.
const DETECT_GAP_MS: i64 = 2000;
const DETECT_STEADY_MS: i32 = 300;
/// Later, a real loss of power makes the chip detect again, which takes longer than this.
const ASK_GAP_MS: i64 = 300;

/// A USB PD hard reset: off within 0.7 s, for up to 1 s, on within 0.3 s, then the detection and the offers.
const PD_RESET_MS: i64 = 4000;
const PD_OFFERS_MS: i32 = 600;
/// Power is back for so long and no offers.
const PD_NO_OFFERS_MS: i32 = 1500;
const PD_ANSWER_MS: i32 = 1000;

const VBUS_5V_MIN: i32 = 4400;
const VBUS_5V_MAX: i32 = 5600;
/// Before the current is raised.
const VBUS_9V_MIN: i32 = 8600;
const VBUS_9V_LOAD_MIN: i32 = 8200;
const VBUS_9V_MAX: i32 = 9500;
const VBUS_9V_SPREAD: i32 = 300;
/// Chip and gauge; at 3 A the wires between them count.
const VBAT_AGREE_MV: i32 = 300;

/// What an end means for the next attempt. `cx_end_text` in cx25890h_main.c.
#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
#[repr(i32)]
enum End {
    /// In five minutes.
    Later,
    /// Not before the next plug.
    Plug,
    /// Not for an hour.
    Hour,
    /// Not before the module is loaded again.
    Trip,
}

/// Why fast charging ends or does not start.
struct Stop(&'static CStr, End);

type Go<T = ()> = Result<T, Stop>;

fn plug<T>(why: &'static CStr) -> Go<T> {
    Err(Stop(why, End::Plug))
}

fn later<T>(why: &'static CStr) -> Go<T> {
    Err(Stop(why, End::Later))
}

fn trip<T>(why: &'static CStr) -> Go<T> {
    Err(Stop(why, End::Trip))
}

const NO_POWER: &CStr = c"no power";
const NO_ANSWER: &CStr = c"charger chip does not answer";
const NO_PD_ANSWER: &CStr = c"USB PD chip does not answer";
const NO_MEASURE: &CStr = c"the chip cannot measure";
const NOT_STEADY: &CStr = c"voltage not steady";
const TOO_HIGH: &CStr = c"voltage too high";
const DISAGREE: &CStr = c"chip and gauge disagree about the battery voltage";
const SOMETHING_ELSE: &CStr = c"something else is plugged in";
const COMPUTER: &CStr = c"a computer is connected";
const TOOK_BACK: &CStr = c"the charger took 9 V back";

fn answered<T>(ret: Res<T>) -> Go<T> {
    ret.map_err(|_| Stop(NO_ANSWER, End::Plug))
}

const fn iin_code(ma: i32) -> i32 {
    (ma - 100) / 50
}

const fn ichg_code(ma: i32) -> i32 {
    ma / 64
}

const fn down_to<const STEP: i32>(val: i32) -> i32 {
    val - val % STEP
}

fn kind(status: i32) -> i32 {
    status >> 5 & 7
}

fn good(status: i32) -> bool {
    status & POWER_GOOD != 0
}

fn is_wall(status: i32) -> bool {
    matches!(kind(status), TYPE_DCP | TYPE_AHVDCP | TYPE_NONSTANDARD)
}

fn set_iin(io: &Ops, code: i32) -> Res<()> {
    io.set(REG_INPUT, IINLIM_MASK, code)
}

fn set_dpdm(io: &Ops, val: i32) -> Res<()> {
    io.set(REG_DPDM, DPDM_MASK, val)
}

/// One measurement by the chip: VBUS and battery in mV. Without power at the plug, the chip keeps showing the last voltage it
/// saw, 8.9 V after a cable was pulled at 9 V, and only the "good" bit says so. That is 0 mV here.
fn measure(f: &Fast, io: &Ops) -> Res<(i32, i32)> {
    io.update(REG_ADC, CONV_START | CONV_RATE | FORCE_DPDM, CONV_START)?;
    let mut ready = false;
    for _ in 0..60 {
        io.sleep(20);
        if io.read(REG_ADC)? & CONV_START == 0 {
            ready = true;
            break;
        }
    }
    if !ready {
        return Err(ETIMEDOUT);
    }
    let val = io.read(REG_VBUSV)?;
    let vbus = if val & VBUS_GD != 0 { 2600 + 100 * (val & 0x7f) } else { 0 };
    let vbat = 2304 + 20 * (io.read(REG_BATV)? & 0x7f);
    f.vbus.set(vbus);
    Ok((vbus, vbat))
}

/// Reads the status register and notes every change. An error counts as no power.
fn status(f: &Fast, io: &Ops) -> i32 {
    let (status, vbus) = match (io.read(REG_STATUS), io.read(REG_VBUSV)) {
        (Ok(status), Ok(vbus)) => (status, vbus & VBUS_GD),
        _ => (0, 0),
    };
    let both = status | vbus << 8;
    if f.trace_last.get() != both {
        f.trace_last.set(both);
        io.trace(Trace::Status, both);
    }
    status
}

fn stopped(f: &Fast, io: &Ops) -> Go {
    if f.abort.get() {
        return later(c"stopped");
    }
    if io.is(Param::Fast) { Ok(()) } else { later(c"switched off") }
}

/// Is this what the attempt started with? For USB PD the USB port stays attached, and its pull-up makes type 6.
fn fits(f: &Fast, status: i32) -> bool {
    kind(status) == TYPE_DCP || !f.qc.get() && is_wall(status)
}

/// Waits, and ends the attempt if the chip reports no power for longer than ASK_GAP_MS or something else is plugged in.
fn wait(f: &Fast, io: &Ops, ms: i32) -> Go {
    let mut left = ms;

    while left > 0 {
        left -= 50;
        stopped(f, io)?;
        io.sleep(50);
        let status = status(f, io);
        if !good(status) {
            // Before the request, any gap ends the attempt. So let go of the data lines at once.
            if !f.gap.get() && !f.asked.get() {
                _ = set_dpdm(io, DPDM_OFF);
            }
            f.gap.set(true);
            if !f.low.get() {
                f.low_since.set(io.now_ms());
            }
            f.low.set(true);
            if io.now_ms() - f.low_since.get() >= ASK_GAP_MS {
                f.gone.set(true);
                return plug(NO_POWER);
            }
            continue;
        }
        // The chip looked at the charger again and chose a limit of its own.
        if f.low.get() {
            answered(set_iin(io, iin_code(IIN_START)))?;
        }
        f.low.set(false);
        if !fits(f, status) {
            f.gone.set(true);
            return plug(SOMETHING_ELSE);
        }
    }
    Ok(())
}

/// Still the charger that fast charging was started with, and not a computer?
fn same_charger(f: &Fast, io: &Ops) -> bool {
    !f.gone.get()
        && !f.pd.detached.get()
        && io.is(Param::Online)
        && f.plug.get() == f.started_plug.get()
        && io.read(REG_STATUS).is_ok_and(|status| good(status) && is_wall(status))
}

/// The input limit for a wall charger at 5 V: what it had before, or for another one what every wall charger may start with.
fn limit_at_5v(f: &Fast, io: &Ops) -> Option<i32> {
    if same_charger(f, io) {
        return Some(f.old_iin.get());
    }
    let status = io.read(REG_STATUS).ok()?;
    (good(status) && is_wall(status)).then_some(iin_code(IIN_PLUG))
}

/// No power, and it does not come back at once. Then nothing is left to be taken back, the next plug starts with 5 V.
/// With USB PD, the CC pins say at once that the cable is gone. While they show a charger, wait a second for its power.
fn power_gone(f: &Fast, io: &Ops) -> bool {
    let mut present = true;

    for i in 0..21 {
        if i >= 6 && (f.qc.get() || !f.pd.attached.get()) {
            break;
        }
        if i > 0 {
            io.sleep(50);
        }
        if !f.qc.get() && f.pd.open.get() {
            pd::alive(&f.pd, io);
        }
        match (io.read(REG_STATUS), io.read(REG_VBUSV)) {
            (Ok(status), Ok(vbus)) if !good(status) => present = vbus & VBUS_GD != 0,
            _ => return false,
        }
        if !f.qc.get() && f.pd.detached.get() && !f.pd.attached.get() {
            return true;
        }
    }
    !present
}

fn is_5v(f: &Fast, io: &Ops) -> bool {
    measure(f, io).is_ok_and(|(vbus, _)| vbus <= VBUS_5V_MAX)
}

fn wait_5v(f: &Fast, io: &Ops, ms: i32) -> bool {
    let begin = io.now_ms();

    loop {
        io.sleep(50);
        pd::alive(&f.pd, io);
        if is_5v(f, io) {
            return true;
        }
        if io.now_ms() - begin >= ms as i64 {
            return false;
        }
    }
}

/// Waits until the power is back after a hard reset, or the cable is pulled.
fn wait_power(f: &Fast, io: &Ops) {
    let begin = io.now_ms();
    let mut steady = 0;

    // With offers coming in, wait until 5 V is agreed on, or the charger resets once more.
    while steady < (if f.pd.mv.get() != 0 { DETECT_STEADY_MS } else { PD_NO_OFFERS_MS }) && io.now_ms() - begin < PD_RESET_MS {
        io.sleep(50);
        steady = if good(status(f, io)) { steady + 50 } else { 0 };
        if steady == 0 && !pd::alive(&f.pd, io) {
            break;
        }
    }
}

/// From 9 V to 5 V: ask for it, else a hard reset, else let go of the CC pins, which looks like a pulled cable to the charger.
/// The charger chip measures if it worked.
fn pd_back(f: &Fast, io: &Ops) -> Res<()> {
    if !f.pd.open.get() {
        return Ok(());
    }
    // Pulled and plugged in again, or the charger has reset itself: this 9 V is over.
    if f.pd.mv.get() == 0 && is_5v(f, io) {
        if !f.pd.detached.get() {
            wait_power(f, io);
        }
        return Ok(());
    }
    if pd::ask(&f.pd, io, 5000).is_ok() && wait_5v(f, io, PD_ANSWER_MS) {
        // Leaving before the charger is done would make it reset itself.
        wait_power(f, io);
        return Ok(());
    }
    io.log(Log::HardReset, 0);
    if pd::hard_reset(&f.pd, io).is_ok() {
        io.sleep(500);
        if wait_5v(f, io, 1000) {
            wait_power(f, io);
            return Ok(());
        }
    }
    io.log(Log::Cut, 0);
    if pd::let_go(&f.pd, io).is_ok() && wait_5v(f, io, 1000) {
        wait_power(f, io);
        return Ok(());
    }
    Err(ERANGE)
}

/// Brings the charger back to 5 V, if there is still one.
fn back_to_5v(f: &Fast, io: &Ops) -> Res<()> {
    if !f.asked.get() || power_gone(f, io) {
        return Ok(());
    }
    if !f.qc.get() {
        pd_back(f, io)?;
    }
    for _ in 0..30 {
        if measure(f, io)?.0 <= VBUS_5V_MAX {
            return Ok(());
        }
        io.sleep(100);
    }
    Err(ERANGE)
}

/// Back to 5 V and the old settings. Runs again from `poll()` if the chip did not answer; until then the watchdog keeps running
/// and is not fed. With `last`, nobody comes back later: put back what can be put back.
fn restore(f: &Fast, io: &Ops, last: bool) -> Res<()> {
    // Every write is tried, also after an error. The least current first. The input voltage floor must go before the voltage
    // does. With FORCE_VINDPM off, the chip picks the value itself and may ignore ours. So write it first, then hand it back.
    let mut ret = set_iin(io, iin_code(IIN_START));
    ret = io.set(REG_VINDPM, 0xff, FORCE_VINDPM | f.old_vindpm.get()).and(ret);
    ret = io.set(REG_VINDPM, FORCE_VINDPM, 0).and(ret);
    ret = io.set(REG_ICHG, ICHG_MASK, f.old_ichg.get()).and(ret);
    if f.asked.get() && f.qc.get() {
        ret = set_dpdm(io, DPDM_5V).and(ret);
        io.sleep(100);
        ret = set_dpdm(io, DPDM_ZERO).and(ret);
        io.sleep(200);
    }
    ret = set_dpdm(io, DPDM_OFF).and(ret);
    if !last {
        ret?;
    }

    let back = back_to_5v(f, io);
    if !last {
        back?;
    }
    f.asked.set(false);

    // As the chip has them by itself, whatever an earlier crash left behind.
    ret = io.set(REG_SYSV, ACOV0, ACOV0).and(ret);
    ret = io.set(REG_TSPCT, ACOV1, ACOV1).and(ret);
    ret = io.set(REG_ADC, ICO_EN | HVDCP_EN, ICO_EN | HVDCP_EN).and(ret);
    ret?;

    // The old input limit belongs to the old charger. After a new plug the chip has chosen one, but it may be overwritten by
    // now. So choose by the type it found. A computer keeps the low limit, and so does a charger that is stuck at 9 V.
    f.care.set(back.is_ok());
    if let Some(code) = limit_at_5v(f, io).filter(|_| back.is_ok()) {
        set_iin(io, code)?;
    }
    f.active.set(false);
    io.idle_watchdog()?;
    back
}

pub fn close(f: &Fast, io: &Ops) {
    pd::close(&f.pd, io);
    io.usb(Usb::Attach);
}

pub fn new_plug(f: &Fast, io: &Ops) {
    f.plug.add(1);
    f.plugged.set(io.boot_s());
    f.tried.set(false);
    f.retry_at.set(0);
}

/// A charger that resets itself looks like a new plug each time. Do not go round in circles, but let people pull the cable.
fn count_loss(f: &Fast, io: &Ops, end: End) -> End {
    if f.on.get() && io.boot_s() - f.started.get() > LOST_S {
        f.lost.set(0);
        f.pulled.set(0);
    } else if !f.qc.get() && f.pd.detached.get() {
        f.pulled.add(1);
    } else if f.gone.get() || !io.is(Param::Online) {
        f.lost.add(1);
    }
    if f.lost.get() > 1 || f.pulled.get() >= PULLED_MAX { end.max(End::Hour) } else { end }
}

fn end(f: &Fast, io: &Ops, Stop(why, end): Stop, last: bool) -> Res<()> {
    let mut end = count_loss(f, io, end);
    let offline = !io.is(Param::Online);

    f.on.set(false);
    f.why.set(why);
    // A hard reset on the way back is not a pulled cable.
    if !f.qc.get() && io.is(Param::Online) {
        f.quiet.set(true);
    }
    let ret = restore(f, io, last);
    let pulled = !f.qc.get() && f.pd.detached.get();
    match ret {
        Ok(()) => {
            close(f, io);
            f.care_until.set(io.boot_s() + CARE_S);
        }
        Err(err) => {
            end = end.max(End::Plug);
            if !f.dirty.get() {
                io.log(Log::Stuck5V, err);
            }
        }
    }
    f.dirty.set(ret.is_err());

    let now = io.boot_s();
    match end {
        End::Trip => f.tripped.set(true),
        End::Hour => {
            f.blocked.set(now + HOUR_S);
            f.lost.set(0);
            f.pulled.set(0);
        }
        _ if !io.is(Param::Online) => {}
        End::Plug => f.tried.set(true),
        End::Later => f.retry_at.set(now + RETRY_S),
    }
    // Whatever happened to the last one, this is another plug, even if it took too little time for others to notice.
    if f.gone.get() || pulled || offline {
        new_plug(f, io);
    }
    if f.quiet.get() {
        // Only now may others hear about it: the USB port is attached again and nothing is on the data lines.
        f.quiet.set(false);
        io.check_power();
    }
    io.log(Log::Ended, end as i32);
    ret
}

/// Has a computer talked to the tablet?
fn no_host(io: &Ops, what: Usb) -> Go {
    match io.usb(what) {
        0 => Ok(()),
        1 => plug(COMPUTER),
        _ => plug(c"USB port not found"),
    }
}

/// May fast charging start? Reads only.
fn may_start(f: &Fast, io: &Ops) -> Go {
    let now = io.boot_s();

    if io.is(Param::Arm) {
        return plug(c"not together with arm=1");
    }
    if f.tripped.get() {
        return plug(c"stopped after an error");
    }
    if io.is(Param::Stopped) {
        return plug(c"charging is stopped");
    }
    if now < BOOT_S {
        return plug(c"the tablet has just started");
    }
    if now - f.plugged.get() < PLUGGED_S {
        return plug(c"just plugged in");
    }
    if now < f.retry_at.get() || now < f.blocked.get() {
        return plug(c"waiting before the next attempt");
    }
    let Some(gauge) = io.gauge() else {
        return plug(c"no battery temperature");
    };
    let test_temp = io.param(Param::TestTemp);
    if gauge.temp < TEMP_MIN || test_temp < TEMP_MIN {
        return plug(c"battery too cold");
    }
    if gauge.temp >= TEMP_MAX || test_temp >= TEMP_MAX {
        return plug(c"battery too warm");
    }
    if gauge.uv >= VBAT_START_UV {
        return plug(c"battery nearly full");
    }
    match io.zone(ZONE_BOARD) {
        None => return plug(c"no board temperature"),
        Some(board) if board >= BOARD_START => return plug(c"board too warm"),
        _ => {}
    }
    let status = answered(io.read(REG_STATUS))?;
    if !good(status) || !is_wall(status) {
        return plug(c"not a wall charger");
    }
    no_host(io, Usb::Host)
}

/// What is plugged in, asked again without the tablet's own pull-up on the data line.
fn detect(f: &Fast, io: &Ops) -> Go {
    let mut last = 0;
    let mut steady = 0;
    let mut ms = 0;

    answered(io.set(REG_ADC, ICO_EN | HVDCP_EN, 0))?;
    answered(set_dpdm(io, DPDM_ZERO))?;
    io.sleep(100);
    status(f, io);
    answered(set_dpdm(io, DPDM_OFF))?;
    answered(io.update(REG_ADC, FORCE_DPDM, FORCE_DPDM))?;
    let begin = io.now_ms();
    io.trace(Trace::Detect, 0);

    // Also when stopped: leaving in the middle of the gap would look like a pulled cable to everyone else.
    while steady < DETECT_STEADY_MS && ms < DETECT_GAP_MS + 2 * DETECT_STEADY_MS as i64 {
        io.sleep(50);
        ms = io.now_ms() - begin;
        last = status(f, io);
        let finished = io.read(REG_ADC).is_ok_and(|val| val & FORCE_DPDM == 0);
        if !good(last) || !finished {
            steady = 0;
            if ms >= DETECT_GAP_MS {
                break;
            }
            continue;
        }
        // The detection sets the input limit itself, for a wall charger to more than wanted.
        if steady == 0
            && let Ok(val) = io.read(REG_INPUT)
        {
            let code = val & IINLIM_MASK;
            f.old_iin.set(f.old_iin.get().min(code));
            io.trace(Trace::Limit, 100 + 50 * code);
            answered(set_iin(io, iin_code(IIN_START)))?;
        }
        steady += 50;
    }
    f.kind.set(kind(last));
    f.low.set(false);
    f.gap.set(false);
    io.log(Log::Detected, kind(last));
    if steady < DETECT_STEADY_MS {
        f.gone.set(!good(last));
        return plug(if good(last) { c"detection did not finish" } else { NO_POWER });
    }
    if kind(last) != TYPE_DCP {
        return plug(c"not a plain wall charger");
    }
    stopped(f, io)
}

/// Input switched off above 10.5 V while this runs, in case the charger answers with 12 V.
fn protect(io: &Ops) -> Go {
    answered(io.set(REG_SYSV, ACOV0, 0))?;
    answered(io.set(REG_TSPCT, ACOV1, ACOV1))?;
    answered(io.set(REG_TIMER, WATCHDOG_MASK, WATCHDOG_40S))?;
    answered(io.feed())
}

/// 9 V must be there and steady before any current is raised.
fn verify(f: &Fast, io: &Ops) -> Go {
    let (mut low, mut high, mut count, mut vbus) = (i32::MAX, 0, 0, 0);

    for _ in 0..20 {
        wait(f, io, 100)?;
        let last = vbus;
        let Ok((now, _)) = measure(f, io) else {
            return plug(NO_MEASURE);
        };
        vbus = now;
        if vbus != last {
            io.trace(Trace::Mv, vbus);
        }
        if vbus > VBUS_9V_MAX {
            return trip(TOO_HIGH);
        }
        if vbus < VBUS_9V_MIN {
            if count > 0 {
                return plug(NOT_STEADY);
            }
            continue;
        }
        low = low.min(vbus);
        high = high.max(vbus);
        count += 1;
        if count == 5 {
            break;
        }
    }
    if count == 0 {
        return plug(match vbus {
            ..VBUS_5V_MIN => NO_POWER,
            VBUS_5V_MIN..=VBUS_5V_MAX => c"the charger stays at 5 V",
            _ => c"wrong voltage",
        });
    }
    if count < 5 || high - low > VBUS_9V_SPREAD {
        return plug(NOT_STEADY);
    }
    // Nothing may have changed during the measurements either.
    wait(f, io, 50)?;
    if f.low.get() {
        return plug(NO_POWER);
    }
    answered(set_iin(io, iin_code(IIN_START)))?;
    answered(io.set(REG_VINDPM, 0xff, VINDPM_9V))?;
    answered(io.feed())
}

/// Quick Charge, 5 V to 9 V.
fn start_qc(f: &Fast, io: &Ops) -> Go {
    f.step.set(c"detection");
    if io.usb(Usb::Detach) != 0 {
        return plug(c"USB port could not be detached");
    }
    detect(f, io)?;
    protect(io)?;

    f.step.set(c"greeting");
    io.trace(Trace::Greeting, 0);
    answered(set_dpdm(io, DPDM_HELLO))?;
    wait(f, io, 2000)?;
    // The last look before 9 V is asked for. After any gap it could be another plug, so a gap ends the attempt.
    let val = status(f, io);
    if !good(val) || kind(val) != TYPE_DCP || f.gap.get() {
        f.gone.set(true);
        return plug(c"power not steady before the request");
    }
    no_host(io, Usb::DetachedHost)?;
    f.step.set(c"asking for 9 V");
    io.trace(Trace::Ask, 0);
    f.asked.set(true);
    answered(set_dpdm(io, DPDM_9V))?;

    verify(f, io)
}

/// First an agreement about 5 V, which also brings the list of offers. A charger that was plugged in before the driver was
/// loaded has given up talking, and only a hard reset wakes it: power is off for one or two seconds.
fn pd_offers(f: &Fast, io: &Ops) -> Go<i32> {
    let p = &f.pd;

    f.step.set(c"USB PD offers");
    // If this fails, the hard reset follows.
    _ = pd::soft_reset(p, io);
    let mut ms = 0;
    while ms < PD_OFFERS_MS && p.mv.get() == 0 {
        ms += 50;
        io.sleep(50);
        status(f, io);
        if !pd::alive(p, io) {
            break;
        }
    }
    if p.mv.get() == 0 && pd::alive(p, io) {
        f.step.set(c"USB PD hard reset");
        io.trace(Trace::Reset, 0);
        if pd::hard_reset(p, io).is_err() {
            return plug(NO_PD_ANSWER);
        }
    }

    // Also when stopped: leaving in the middle of the gap would look like a pulled cable to everyone else.
    let begin = io.now_ms();
    let (mut last, mut steady, mut back, mut val) = (0, 0, 0, 0);
    while steady < DETECT_STEADY_MS && last < PD_RESET_MS {
        io.sleep(50);
        let ms = io.now_ms() - begin;
        val = status(f, io);
        if !pd::alive(p, io) {
            break;
        }
        if good(val) {
            back += ms - last;
            if p.mv.get() != 0 {
                steady += 50;
            } else if back > PD_NO_OFFERS_MS as i64 {
                return plug(c"the charger offers no USB PD");
            }
        } else {
            steady = 0;
            back = 0;
        }
        last = ms;
    }
    f.kind.set(kind(val));
    if steady < DETECT_STEADY_MS {
        f.gone.set(!good(val) || !p.attached.get());
        return plug(if f.gone.get() { NO_POWER } else { c"the charger offers no USB PD" });
    }
    io.log(Log::Offers, 0);
    Ok(val)
}

/// USB PD, 5 V to 9 V.
fn start_pd(f: &Fast, io: &Ops) -> Go {
    let p = &f.pd;

    // The chip must not start a Quick Charge of its own when it detects the charger again.
    answered(io.set(REG_ADC, ICO_EN | HVDCP_EN, 0))?;
    protect(io)?;
    let status = pd_offers(f, io)?;
    stopped(f, io)?;
    if !fits(f, status) {
        return plug(c"not a wall charger");
    }
    // After a hard reset the chip has chosen a limit again. Never more than the charger offers at 5 V.
    let code = answered(io.read(REG_INPUT))? & IINLIM_MASK;
    answered(set_iin(io, iin_code(IIN_WAIT)))?;
    if code != iin_code(IIN_START) {
        f.old_iin.set(f.old_iin.get().min(code));
    }
    if p.ma.get() >= 100 {
        f.old_iin.set(f.old_iin.get().min(iin_code(p.ma.get())));
    }
    if io.is(Param::Look) {
        return plug(c"only looked");
    }
    if pd::find(p, FAST_MV).is_none() {
        return plug(c"the charger offers no 9 V");
    }
    no_host(io, Usb::Host)?;

    f.step.set(c"asking for 9 V");
    io.trace(Trace::Ask, 0);
    f.gap.set(false);
    f.low.set(false);
    f.asked.set(true);
    if pd::ask(p, io, FAST_MV).is_err() {
        return plug(NO_PD_ANSWER);
    }
    let mut ms = 0;
    while ms < PD_ANSWER_MS && p.mv.get() != FAST_MV {
        ms += 50;
        wait(f, io, 50)?;
        if !pd::alive(p, io) {
            f.gone.set(true);
            return plug(NO_POWER);
        }
        if p.refused.get() {
            return plug(c"the charger refuses 9 V");
        }
    }
    if p.mv.get() != FAST_MV {
        return plug(c"the charger does not answer");
    }
    verify(f, io)?;
    // The charger may have changed its mind meanwhile.
    if p.mv.get() == FAST_MV { Ok(()) } else { plug(TOOK_BACK) }
}

/// Everything from the first change to steady 9 V.
fn raise(f: &Fast, io: &Ops) -> Go {
    status(f, io);
    // Little load first: the chip derives its lowest input voltage from what it measures.
    answered(set_iin(io, iin_code(IIN_START)))?;
    answered(io.set(REG_ICHG, ICHG_MASK, f.old_ichg.get()))?;
    io.sleep(200);
    let (Ok((vbus, vbat)), Some(gauge)) = (measure(f, io), io.gauge()) else {
        return plug(NO_MEASURE);
    };
    let over = !f.qc.get() && vbus > VBUS_5V_MAX;
    if !over && !(VBUS_5V_MIN..=VBUS_5V_MAX).contains(&vbus) {
        return plug(c"the voltage is not 5 V to begin with");
    }
    if !over && (vbat - gauge.uv / 1000).abs() > VBAT_AGREE_MV {
        return plug(DISAGREE);
    }
    io.trace(Trace::Mv, vbus);

    // From here on, nobody else hears about power until the attempt is over.
    f.quiet.set(true);
    if f.qc.get() {
        start_qc(f, io)?;
    } else {
        f.step.set(c"USB PD chip");
        let opened = pd::open(&f.pd, io);
        if over {
            // Left over from a crash. Going back brings 5 V.
            f.asked.set(f.pd.open.get());
            return later(c"the voltage was not 5 V to begin with");
        }
        opened.or_else(plug)?;
        start_pd(f, io)?;
    }
    // Clears what was stored before.
    answered(io.read(REG_FAULT)).map(|_| ())
}

fn start(f: &Fast, io: &Ops) {
    if let Err(Stop(why, _)) = may_start(f, io) {
        f.why.set(why);
        return;
    }
    let (Ok(iin), Ok(ichg), Ok(vindpm), Ok(dpm), Ok(0)) =
        (io.read(REG_INPUT), io.read(REG_ICHG), io.read(REG_VINDPM), io.read(REG_DPM), io.read(REG_DPDM))
    else {
        return;
    };
    // If these are left over from a crash at 9 V, take the chip's own values.
    f.old_ichg.set((ichg & ICHG_MASK).min(ichg_code(2048)));
    f.old_vindpm.set(if vindpm & FORCE_VINDPM != 0 { VINDPM_5V } else { vindpm });
    // What the chip chose for this charger. It lowers its limit by itself when the charger gets weak.
    if f.old_iin.get() == 0 || f.started_plug.get() != f.plug.get() {
        let mut code = iin & IINLIM_MASK;
        // 0 while the chip has not looked for the best limit since the plug.
        if dpm & IDPM_LIM > iin_code(IIN_START) {
            code = code.min(dpm & IDPM_LIM);
        }
        // The chip gives every wall charger more than a computer. So this is a leftover of ours.
        f.old_iin.set(if code <= iin_code(IIN_START) { iin_code(IIN_PLUG) } else { code });
    }
    f.asked.set(false);
    f.started_plug.set(f.plug.get());
    f.qc.set(io.is(Param::Qc));
    f.active.set(true);
    f.started.set(io.boot_s());
    f.gone.set(false);
    f.pd.detached.set(false);
    f.kind.set(0);
    f.trace_last.set(-1);
    f.step.set(c"measuring");
    io.trace(Trace::Begin, 0);
    io.log(Log::Looking, 0);

    if let Err(Stop(why, mut next)) = raise(f, io) {
        io.log(Log::Trace, 0);
        if next == End::Plug && (f.abort.get() || !io.is(Param::Fast)) {
            next = End::Later;
        }
        _ = end(f, io, Stop(why, next), false);
        return;
    }
    f.on.set(true);
    f.step.set(c"9 V");
    f.quiet.set(false);
    io.check_power();
    f.iin.set(IIN_START);
    f.ichg.set(f.old_ichg.get() * 64);
    // The same power at 9 V as before at 5 V, so that charging is never slower than without all this.
    f.iin_min.set(down_to::<50>((100 + 50 * f.old_iin.get()) * 51 / 89 + 49).clamp(1000, 1400));
    f.ichg_min.set(f.ichg.get().min(ICHG_MA));
    f.iin_max.set(if f.qc.get() { IIN_MA } else { IIN_MA.min(down_to::<50>(f.pd.ma.get())) });
    f.ichg_max.set(ICHG_MA);
    for int in [&f.no_reading, &f.nearly_full, &f.level, &f.set, &f.avg, &f.board] {
        int.set(0);
    }
    let now = io.boot_s();
    for time in [&f.polled, &f.changed, &f.board_changed] {
        time.set(now);
    }
    f.why.set(c"on");
    io.log(Log::Trace, 0);
    io.log(Log::On, f.vbus.get());
}

/// How much of 1000 is left with this much room below the end of the band.
fn share<const BAND: i32>(room: i32) -> i32 {
    room.clamp(0, BAND) * 1000 / BAND
}

/// Once a second. The load needs no term of its own: the input feeds the tablet first, so load takes current from the battery
/// at once, and its heat arrives at the board's sensor before it arrives at the back.
fn heat(f: &Fast, io: &Ops, board: i32, temp: i32) {
    // The hottest part of the processor, 0 if unknown.
    let soc = ZONES_SOC.filter_map(|zone| io.zone(zone)).fold(0, i32::max);
    f.screen.set(io.is(Param::Screen));
    let target = if f.screen.get() { HEAT_SCREEN_ON } else { HEAT_SCREEN_OFF };
    if f.avg.get() == 0 {
        f.avg.set(board);
        f.slow.set(board);
        f.soc.set(soc);
        f.target.set(target);
    }
    f.avg.add((board - f.avg.get()) / 16);
    f.slow.add((f.avg.get() - f.slow.get()) / 64);
    f.soc.add((soc - f.soc.get()) / 16);
    f.target.add((target - f.target.get()).clamp(-HEAT_TARGET_STEP, HEAT_TARGET_STEP));

    // While it gets warmer, act on what it will be in about a minute.
    let hot = f.avg.get() + (f.avg.get() - f.slow.get()).max(0);
    let want = share::<HEAT_BAND>(f.target.get() + HEAT_BAND - hot)
        .min(share::<HEAT_BATTERY_BAND>(HEAT_BATTERY + HEAT_BATTERY_BAND - temp))
        .min(share::<HEAT_SOC_BAND>(HEAT_SOC + HEAT_SOC_BAND - f.soc.get()));
    let level = f.level.add((want - f.level.get()).clamp(-HEAT_DOWN, HEAT_UP));
    if (level - f.set.get()).abs() >= HEAT_SMALL || level == 0 || level == 1000 {
        f.set.set(level);
    }
}

/// Are the settings still ours? If the watchdog ran out or the chip was reset, they are not.
fn kept(f: &Fast, io: &Ops) -> bool {
    let shows = |reg, mask, bits| io.read(reg).is_ok_and(|val| val & mask == bits);

    shows(REG_INPUT, IINLIM_MASK, iin_code(f.iin.get()))
        && shows(REG_ICHG, ICHG_MASK, ichg_code(f.ichg.get()))
        && shows(REG_VINDPM, 0xff, VINDPM_9V)
        && shows(REG_TIMER, WATCHDOG_MASK, WATCHDOG_40S)
        && shows(REG_DPDM, DPDM_MASK, if f.qc.get() { DPDM_9V } else { DPDM_OFF })
}

/// The battery's own readings. None for two checks at most.
fn check_gauge(f: &Fast, io: &Ops, now: i64) -> Go<Option<Gauge>> {
    let Some(gauge) = io.gauge() else {
        if f.no_reading.add(1) >= 3 {
            return later(c"no battery temperature");
        }
        return Ok(None);
    };
    f.no_reading.set(0);
    if gauge.temp != f.temp.get() || gauge.uv != f.uv.get() || gauge.ua != f.ua.get() {
        f.changed.set(now);
    }
    f.temp.set(gauge.temp);
    f.uv.set(gauge.uv);
    f.ua.set(gauge.ua);
    let test_temp = io.param(Param::TestTemp);
    if gauge.temp < TEMP_STAY_MIN || test_temp < TEMP_STAY_MIN {
        return later(c"battery too cold");
    }
    if gauge.temp >= TEMP_STAY_MAX || test_temp >= TEMP_STAY_MAX {
        return later(c"battery too warm");
    }
    if now - f.changed.get() > FROZEN_S {
        return later(c"gauge readings do not change");
    }
    Ok(Some(gauge))
}

fn check_board(f: &Fast, io: &Ops, now: i64) -> Go<i32> {
    let Some(board) = io.zone(ZONE_BOARD) else {
        return later(c"no board temperature");
    };
    if board >= BOARD_MAX {
        return later(c"board too warm");
    }
    if board != f.board.get() {
        f.board_changed.set(now);
    }
    f.board.set(board);
    if now - f.board_changed.get() > BOARD_FROZEN_S {
        return plug(c"board temperature does not change");
    }
    if board < f.temp.get() * 100 - HEAT_BATTERY_APART
        || io.zone(ZONE_COOL).is_some_and(|cool| board < cool - HEAT_SOC_APART)
    {
        return plug(c"board temperature cannot be right");
    }
    Ok(board)
}

/// Once a second while 9 V is on.
fn check(f: &Fast, io: &Ops) -> Go {
    if !io.is(Param::Online) {
        return plug(NO_POWER);
    }
    let now = io.boot_s();
    let late = now - f.polled.get() > LATE_S;
    f.polled.set(now);
    if !io.is(Param::Fast) {
        return later(c"switched off");
    }
    if io.is(Param::Stopped) {
        return later(c"charging is stopped");
    }
    if late {
        return later(c"last check too long ago");
    }
    let limit = io.param(Param::FastS);
    if limit > 0 && now - f.started.get() >= limit as i64 {
        return plug(c"time is up");
    }
    let gauge = check_gauge(f, io, now)?;
    let board = check_board(f, io, now)?;
    heat(f, io, board, f.temp.get());
    if gauge.is_some_and(|gauge| gauge.uv > VBAT_MAX_UV) {
        return trip(c"battery voltage too high");
    }

    // First what a pulled cable changes. That is no fault, and the chip may have new settings then.
    let status = answered(io.read(REG_STATUS))?;
    if !good(status) {
        return plug(NO_POWER);
    }
    if !f.qc.get() && (!pd::alive(&f.pd, io) || f.pd.detached.get()) {
        return plug(c"no charger on the CC pins");
    }
    if !fits(f, status) {
        return plug(SOMETHING_ELSE);
    }
    if !f.qc.get() && f.pd.mv.get() != FAST_MV {
        return plug(TOOK_BACK);
    }
    let Ok((vbus, vbat)) = measure(f, io) else {
        return plug(NO_MEASURE);
    };
    if vbus > VBUS_9V_MAX {
        return trip(TOO_HIGH);
    }
    if vbus < VBUS_9V_LOAD_MIN {
        return plug(c"voltage dropped");
    }
    if !kept(f, io) {
        const LOST: &CStr = c"the chip lost the settings";
        // Did it look at the plug again because of a gap that nobody saw?
        let replug = f.pd.detached.get() || f.plug.get() != f.started_plug.get();
        return if replug { later(LOST) } else { trip(LOST) };
    }
    answered(io.feed())?;
    if answered(io.read(REG_FAULT))? & FAULT_STOP != 0 {
        return plug(c"the chip reports a fault");
    }
    if status & CHRG_MASK == CHRG_DONE {
        return plug(c"battery full");
    }
    // The rest is as it always was: the last, slow part at 5 V.
    if gauge.is_some_and(|gauge| gauge.uv >= VBAT_START_UV && gauge.ua < 1_000_000) {
        f.nearly_full.add(1);
    } else {
        f.nearly_full.set(0);
    }
    if f.nearly_full.get() >= NEARLY_FULL_S {
        return plug(c"battery nearly full");
    }
    if gauge.is_some_and(|gauge| (vbat - gauge.uv / 1000).abs() > VBAT_AGREE_MV) {
        return plug(DISAGREE);
    }
    let batv = answered(io.read(REG_BATV))?;
    let dpm = answered(io.read(REG_DPM))?;
    f.ichgr.set((answered(io.read(REG_ICHGR))? & 0x7f) * 50);
    f.dpm.set(dpm);

    // A weak charger or a hot chip gets a lower limit that stays until the next start. Below what 5 V gives, 5 V is better.
    if dpm & VDPM_STAT != 0 {
        f.iin_max.set(f.iin.get() - IIN_LESS);
        if f.iin_max.get() < f.iin_min.get() {
            return plug(c"the charger is too weak");
        }
    }
    if batv & THERM_STAT != 0 {
        f.ichg_max.set(f.ichg_max.get().min(f.ichg.get() - 2 * ICHG_STEP));
        if f.ichg_max.get() < f.ichg_min.get() {
            return plug(c"the chip is too hot");
        }
    }
    currents(f, io, gauge.is_none())
}

/// Sets what the heat allows, in steps on the way up.
fn currents(f: &Fast, io: &Ops, blind: bool) -> Go {
    let part = |least: &crate::Int, most: &crate::Int| (most.get() - least.get()) * f.set.get() / 1000;
    let iin = f.iin_min.get() + down_to::<50>(part(&f.iin_min, &f.iin_max));
    let ichg = f.ichg_min.get() + down_to::<64>(part(&f.ichg_min, &f.ichg_max));
    let iin = iin.min(f.iin.get() + IIN_STEP);
    let ichg = if blind { ICHG_BLIND } else { ichg.min(f.ichg.get() + ICHG_STEP) };

    if ichg != f.ichg.get() {
        f.ichg.set(ichg);
        answered(io.set(REG_ICHG, ICHG_MASK, ichg_code(ichg)))?;
    }
    if iin != f.iin.get() {
        f.iin.set(iin);
        answered(set_iin(io, iin_code(iin)))?;
    }
    Ok(())
}

pub fn work(f: &Fast, io: &Ops) -> bool {
    if f.on.get() {
        if let Err(stop) = check(f, io) {
            _ = end(f, io, stop, false);
        }
    } else if !f.dirty.get() && io.is(Param::Online) {
        start(f, io);
    }
    f.on.get()
}

/// Costs nothing while fast=0.
pub fn poll(f: &Fast, io: &Ops) -> bool {
    if f.dirty.get() {
        if restore(f, io, false).is_ok() {
            f.dirty.set(false);
            close(f, io);
            io.log(Log::Back, 0);
        }
        return false;
    }
    if f.on.get() {
        return io.is(Param::Stopped);
    }
    // After the attempt, the watchdog runs out once and may lower the input limit, also that of the next charger. Put it back
    // once, without watchdog. The chip itself gives every wall charger more than IIN_START.
    if f.care.get() && !io.is(Param::Stopped) {
        if io.boot_s() > f.care_until.get() {
            f.care.set(false);
        } else if let Some(code) = limit_at_5v(f, io)
            && let Ok(val) = io.read(REG_INPUT)
            && val & IINLIM_MASK < if same_charger(f, io) { code } else { iin_code(IIN_START) + 1 }
        {
            f.care.set(false);
            f.no_watchdog.set(true);
            if io.idle_watchdog().and_then(|()| set_iin(io, code)).is_err() {
                io.log(Log::NoLimit, 0);
            }
        }
    }
    io.is(Param::Fast) && io.is(Param::Online) && !f.tried.get()
}

pub fn stop(f: &Fast, io: &Ops, last: bool) -> i32 {
    if !f.on.get() && !f.dirty.get() {
        return 0;
    }
    let why = if last { c"driver unloaded" } else { c"going to sleep" };
    end(f, io, Stop(why, End::Later), last).err().unwrap_or(0)
}
