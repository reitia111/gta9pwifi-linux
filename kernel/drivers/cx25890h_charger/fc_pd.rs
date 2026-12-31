// SPDX-License-Identifier: GPL-2.0
//! USB Power Delivery for fast charging.
//!
//! The CPS8851 (ConvenientPower, bus 0, address 0x4e) talks to the charger over the USB-C CC line. Its registers follow the
//! USB TCPCI standard and the Richtek RT1711H. This is the smallest part of the protocol that a consumer needs: read the
//! offers, take 5 V, then the fixed 9 V offer, and go back to 5 V. It speaks PD revision 2.0, which every later charger
//! accepts.
//!
//! It can never supply power: it writes only Rd (or open) to the CC pins and never the VCONN bit, and it rejects every swap
//! of roles. It never asks for anything but the fixed 5 V and 9 V offers.
//!
//! The charger waits only about 24 ms for an answer to its offers. So the interrupt thread answers, and the rest only looks at
//! the result. If the interrupt line does not work, the chip is asked every few ms instead.

use crate::{EIO, ENOENT, Ops, Pd, PdHw, Res};
use core::ffi::CStr;

const VID: i32 = 0x315c;
const PID: i32 = 0x8851;

const REG_VID: u32 = 0x00;
const REG_PID: u32 = 0x02;
const REG_ALERT: u32 = 0x10;
const ALERT_CC: i32 = 1 << 0;
const ALERT_RX: i32 = 1 << 2;
const ALERT_RX_HARD_RESET: i32 = 1 << 3;
const ALERT_TX_FAILED: i32 = 1 << 4;
const ALERT_TX_DISCARDED: i32 = 1 << 5;
const ALERT_TX_SUCCESS: i32 = 1 << 6;
const ALERT_RX_OVERFLOW: i32 = 1 << 10;
const ALERT_RX_ANY: i32 = ALERT_RX | ALERT_RX_OVERFLOW;
const ALERT_TX_ANY: i32 = ALERT_TX_SUCCESS | ALERT_TX_FAILED | ALERT_TX_DISCARDED;
const ALERT_USED: i32 = ALERT_CC | ALERT_RX_ANY | ALERT_RX_HARD_RESET | ALERT_TX_ANY;
const REG_ALERT_MASK: u32 = 0x12;
const REG_CONTROL: u32 = 0x19;
const CONTROL_CC2: i32 = 1 << 0;
const REG_ROLE: u32 = 0x1a;
/// Rd on both pins.
const ROLE_SINK: i32 = 0x0a;
const ROLE_OPEN: i32 = 0x0f;
const REG_POWER_CONTROL: u32 = 0x1c;
const POWER_VCONN: i32 = 1 << 0;
const REG_CC: u32 = 0x1d;
const REG_HEADER_INFO: u32 = 0x2e;
/// Consumer, device, revision 2.0.
const HEADER_INFO_SINK: i32 = 0x02;
const REG_RX_DETECT: u32 = 0x2f;
/// Messages and hard reset.
const RX_DETECT_ON: i32 = 1 << 0 | 1 << 5;
const REG_RX: u32 = 0x30;
const REG_RX_DATA: u32 = 0x34;
const REG_TRANSMIT: u32 = 0x50;
/// To the charger, 3 repeats.
const TRANSMIT_MESSAGE: i32 = 0x30;
const TRANSMIT_HARD_RESET: i32 = 0x05;
const REG_TX: u32 = 0x51;
// From here on the maker's own, as in Samsung's driver and in tcpci_rt1711h.c. Without "ship off" the chip sees nothing.
const REG_NOISE_LEVEL: u32 = 0x93;
const REG_ALERT2: u32 = 0x98;
const REG_MASK2: u32 = 0x99;
const REG_IDLE: u32 = 0x9b;
const IDLE_SHIP_OFF: i32 = 0x2a;
/// Resets the chip if an interrupt is left waiting.
const REG_INT_RESET: u32 = 0x9c;
const REG_I2C_RESET: u32 = 0x9e;
const REG_RESET: u32 = 0xa0;
const REG_CC_FILTER: u32 = 0xa1;
const REG_NOISE_ON: u32 = 0xaf;

/// Ours, to tell data messages from control messages.
const DATA: i32 = 0x100;
const ACCEPT: i32 = 3;
const REJECT: i32 = 4;
const PS_RDY: i32 = 6;
const GET_SOURCE_CAP: i32 = 7;
const GET_SINK_CAP: i32 = 8;
const DR_SWAP: i32 = 9;
const PR_SWAP: i32 = 10;
const VCONN_SWAP: i32 = 11;
const WAIT: i32 = 12;
const SOFT_RESET: i32 = 13;
const SOURCE_CAP: i32 = DATA | 1;
const REQUEST: i32 = DATA | 2;
const SINK_CAP: i32 = DATA | 4;

pub const FAST_MV: i32 = 9000;
/// What Samsung's kernel asks for.
const FAST_MA: i32 = 1670;
const FAST_MIN_MA: i32 = 1500;

/// 5 V 3 A, able to use more than 5 V, and what is asked for at 9 V.
const NEEDS: [u32; 2] = [fixed(5000, 3000) | 1 << 26, fixed(FAST_MV, FAST_MA)];

const fn fixed(mv: i32, ma: i32) -> u32 {
    ((mv / 50) << 10 | ma / 10) as u32
}

fn offer_mv(offer: i32) -> Option<i32> {
    // The two upper bits say what kind of offer it is. 0 is a fixed voltage.
    if (offer as u32) >> 30 != 0 { None } else { Some((offer >> 10 & 0x3ff) * 50) }
}

fn offer_ma(offer: i32) -> i32 {
    (offer & 0x3ff) * 10
}

fn send(pd: &Pd, io: &Ops, kind: i32, data: &[u32]) -> Res<()> {
    let count = data.len().min(2) as i32;
    let header = (kind & 0x1f | 1 << 6 | (pd.tx_id.get() & 7) << 9 | count << 12) as u16;
    let [low, high] = header.to_le_bytes();
    let mut buf = [0; 16];
    let words = data.iter().take(2).flat_map(|w| w.to_le_bytes());
    let bytes = [(2 + 4 * count) as u8, low, high].into_iter().chain(words);
    for (to, from) in buf.iter_mut().zip(bytes) {
        *to = from;
    }
    let ret = io
        .pd_put_block(REG_TX, &buf, (3 + 4 * count) as u32)
        .and_then(|()| io.pd_put(REG_TRANSMIT, TRANSMIT_MESSAGE));
    pd.sending.set(ret.is_ok());
    pd.failed.set(ret.is_err());
    ret
}

fn forget(pd: &Pd) {
    pd.tx_id.set(0);
    pd.rx_id.set(-1);
    pd.sending.set(false);
    pd.accepted.set(false);
    pd.ask_mv.set(0);
}

/// Whatever comes next may be another charger or a computer: 9 V must be asked for anew.
fn back_to_5v(pd: &Pd) {
    forget(pd);
    pd.mv.set(0);
    pd.want_mv.set(5000);
}

/// The chip switches these off after a hard reset.
fn listen(io: &Ops) -> Res<()> {
    io.pd_put16(REG_ALERT_MASK, ALERT_USED)?;
    io.pd_put(REG_RX_DETECT, RX_DETECT_ON)
}

/// The number of the fixed offer for this voltage, counted from 1, and its current.
pub fn find(pd: &Pd, mv: i32) -> Option<(i32, i32)> {
    (1..=pd.offers.get())
        .zip(&pd.offer)
        .map(|(number, offer)| (number, offer.get()))
        .find(|&(_, offer)| offer_mv(offer) == Some(mv) && (mv != FAST_MV || offer_ma(offer) >= FAST_MIN_MA))
        .map(|(number, offer)| (number, offer_ma(offer)))
}

/// Asks for `mv`, or for 5 V if there is no such offer.
fn request(pd: &Pd, io: &Ops, mv: i32) -> Res<()> {
    let (mv, number, ma) = match (find(pd, mv), find(pd, 5000)) {
        (Some((number, ma)), _) if mv == FAST_MV => (FAST_MV, number, ma.min(FAST_MA)),
        // 5 V is always the first offer.
        (_, Some((1, ma))) => (5000, 1, ma),
        _ => return Err(ENOENT),
    };
    pd.ask_mv.set(mv);
    pd.ask_ma.set(ma);
    pd.accepted.set(false);
    pd.refused.set(false);
    send(pd, io, REQUEST, &[(number << 28 | 1 << 24 | (ma / 10) << 10 | ma / 10) as u32])
}

fn message(pd: &Pd, io: &Ops, header: i32, data: &[u8; 28]) {
    let count = header >> 12 & 7;
    let id = header >> 9 & 7;
    let kind = header & 0x1f | if count != 0 { DATA } else { 0 };

    if header & 1 << 15 != 0 {
        return;
    }
    // If an answer cannot be sent, the charger resets itself, which is noticed.
    if kind == SOFT_RESET {
        forget(pd);
        _ = send(pd, io, ACCEPT, &[]);
        return;
    }
    if id == pd.rx_id.get() {
        return;
    }
    pd.rx_id.set(id);

    match kind {
        SOURCE_CAP => {
            pd.offers.set(count);
            for (offer, bytes) in pd.offer.iter().zip(data.as_chunks::<4>().0).take(count as usize) {
                offer.set(i32::from_le_bytes(*bytes));
            }
            // A smaller 9 V offer than agreed: back to 5 V rather than drawing too much until the current is lowered.
            if pd.mv.get() == FAST_MV && find(pd, FAST_MV).is_none_or(|(_, ma)| ma < pd.ma.get()) {
                pd.want_mv.set(5000);
            }
            _ = request(pd, io, pd.want_mv.get());
        }
        ACCEPT => pd.accepted.set(pd.ask_mv.get() != 0),
        REJECT | WAIT => {
            pd.refused.set(pd.ask_mv.get() != 0);
            pd.ask_mv.set(0);
        }
        PS_RDY if pd.accepted.get() => {
            pd.ma.set(pd.ask_ma.get());
            pd.mv.set(pd.ask_mv.get());
            pd.accepted.set(false);
            pd.ask_mv.set(0);
        }
        GET_SINK_CAP => _ = send(pd, io, SINK_CAP, &NEEDS),
        GET_SOURCE_CAP | DR_SWAP | PR_SWAP | VCONN_SWAP => _ = send(pd, io, REJECT, &[]),
        _ => {}
    }
}

/// Which pin the charger pulls up. Its strength says how much current it allows without talking.
fn look_at_cc(pd: &Pd, io: &Ops) -> Res<()> {
    let cc = io.pd_get(REG_CC)?;
    let (cc1, cc2) = (cc & 3, cc >> 2 & 3);

    if (cc1 == 0) == (cc2 == 0) {
        if pd.attached.get() && !pd.cut.get() {
            pd.detached.set(true);
        }
        pd.attached.set(false);
        pd.offers.set(0);
        back_to_5v(pd);
        return Ok(());
    }
    pd.rp.set(if cc1 != 0 { cc1 } else { cc2 });
    io.pd_put(REG_CONTROL, if cc2 != 0 { CONTROL_CC2 } else { 0 })?;
    // 0.35 and 0.75 V as limits for the signal, or 0.55 V for the weakest pull-up
    io.pd_put(REG_NOISE_ON, (pd.rp.get() > 1) as i32)?;
    io.pd_put(REG_NOISE_LEVEL, 0x81)?;
    pd.attached.set(true);
    Ok(())
}

fn receive(pd: &Pd, io: &Ops, alert: i32) -> Res<()> {
    let mut buf = [0; 28];
    let mut data = [0; 28];

    io.pd_get_block(REG_RX, &mut buf, 4)?;
    let [size, frame, low, high, ..] = buf;
    if size > 3 {
        io.pd_get_block(REG_RX_DATA, &mut data, size as u32 - 3)?;
    }
    io.pd_put16(REG_ALERT, ALERT_RX_ANY)?;
    // The count must match, and only the charger itself counts, not the plug of the cable.
    if alert & ALERT_RX != 0 && frame & 7 == 0 && size as i32 == 3 + 4 * (high as i32 >> 4 & 7) {
        message(pd, io, u16::from_le_bytes([low, high]) as i32, &data);
    }
    Ok(())
}

/// Handles what the chip has to say. Returns the number of alerts.
pub fn service(pd: &Pd, io: &Ops) -> Res<i32> {
    for n in 0..8 {
        let alert = io.pd_get16(REG_ALERT)? & ALERT_USED;
        if alert == 0 {
            return Ok(n);
        }
        if alert & !ALERT_RX_ANY != 0 {
            io.pd_put16(REG_ALERT, alert & !ALERT_RX_ANY)?;
        }
        if alert & ALERT_CC != 0 {
            look_at_cc(pd, io)?;
        }
        if alert & ALERT_RX_HARD_RESET != 0 {
            back_to_5v(pd);
            pd.offers.set(0);
            pd.resets.add(1);
            listen(io)?;
        }
        if pd.sending.get() && alert & ALERT_TX_ANY != 0 {
            pd.sending.set(false);
            if alert & ALERT_TX_SUCCESS != 0 {
                pd.tx_id.set(pd.tx_id.get() + 1 & 7);
            } else {
                pd.failed.set(true);
            }
        }
        if alert & ALERT_RX_ANY != 0 {
            receive(pd, io, alert)?;
        }
    }
    Ok(8)
}

/// The line is low without a reason that we know. Do without it.
fn line_stuck(pd: &Pd, io: &Ops) {
    io.pd_hw(PdHw::Stuck);
    pd.polling.set(true);
    io.pd_hw(PdHw::Poll);
}

/// Returns true if the interrupt is of no use and must be switched off.
pub fn interrupt(pd: &Pd, io: &Ops) -> bool {
    if service(pd, io).is_ok_and(|n| n > 0) {
        pd.idle.set(0);
        return false;
    }
    match pd.idle.add(1) {
        10 => {
            // Nothing that we asked for. Clear everything else, as Samsung's driver does each time.
            _ = io.pd_put16(REG_ALERT, 0xffff & !ALERT_USED);
            if let Ok(alert) = io.pd_get(REG_ALERT2)
                && alert > 0
            {
                _ = io.pd_put(REG_ALERT2, alert);
            }
            false
        }
        20 => {
            line_stuck(pd, io);
            true
        }
        _ => false,
    }
}

/// Catches what the interrupt missed. An error several times in a row counts as no charger.
pub fn alive(pd: &Pd, io: &Ops) -> bool {
    io.pd_locked(|| {
        if service(pd, io).is_err() {
            pd.errors.add(1);
        } else {
            pd.errors.set(0);
        }
        pd.attached.get() && pd.errors.get() < 3
    })
}

pub fn ask(pd: &Pd, io: &Ops, mv: i32) -> Res<()> {
    io.pd_locked(|| {
        pd.want_mv.set(mv);
        request(pd, io, mv)
    })
}

/// Start the talk over without cutting the power.
pub fn soft_reset(pd: &Pd, io: &Ops) -> Res<()> {
    io.pd_locked(|| {
        back_to_5v(pd);
        send(pd, io, SOFT_RESET, &[])
    })
}

/// The charger switches its power off for up to about 2 s and starts again with 5 V.
pub fn hard_reset(pd: &Pd, io: &Ops) -> Res<()> {
    io.pd_locked(|| {
        pd.want_mv.set(5000);
        let ret = io.pd_put(REG_TRANSMIT, TRANSMIT_HARD_RESET);
        io.sleep(20);
        back_to_5v(pd);
        pd.offers.set(0);
        ret.and_then(|()| listen(io))
    })
}

/// As if the cable was pulled for a moment: a USB-C charger must switch off.
pub fn let_go(pd: &Pd, io: &Ops) -> Res<()> {
    io.pd_locked(|| {
        pd.cut.set(true);
        let open = io.pd_put(REG_ROLE, ROLE_OPEN);
        io.sleep(1000);
        back_to_5v(pd);
        io.pd_put(REG_ROLE, ROLE_SINK).and(open)
    })
}

pub fn close(pd: &Pd, io: &Ops) {
    if !pd.open.get() {
        return;
    }
    io.pd_hw(PdHw::Quiet);
    pd.polling.set(false);
    // Back to the state after power-on, which has the sink resistors on the CC pins. The line stays low then.
    _ = io.pd_put(REG_RX_DETECT, 0);
    _ = io.pd_put(REG_RESET, 1);
    io.pd_hw(PdHw::Close);
    pd.open.set(false);
    pd.attached.set(false);
    pd.mv.set(0);
}

fn set_up(pd: &Pd, io: &Ops) -> Res<()> {
    let reset = io.pd_put(REG_RESET, 1);
    io.sleep(20);
    reset?;
    io.pd_put16(REG_ALERT_MASK, 0)?;
    io.pd_put(REG_IDLE, IDLE_SHIP_OFF)?;
    io.pd_put(REG_INT_RESET, 0)?;
    io.pd_put(REG_I2C_RESET, 0x8f)?;
    io.pd_put(REG_ROLE, ROLE_SINK)?;
    io.pd_put(REG_CC_FILTER, 10)?;
    io.pd_put(REG_MASK2, 0)?;
    io.pd_put(REG_HEADER_INFO, HEADER_INFO_SINK)?;
    if io.pd_get(REG_POWER_CONTROL)? & POWER_VCONN != 0 {
        return Err(EIO);
    }
    for _ in 0..10 {
        io.sleep(50);
        look_at_cc(pd, io)?;
        if pd.attached.get() {
            break;
        }
    }
    io.pd_put16(REG_ALERT, 0xffff)
}

pub fn open(pd: &Pd, io: &Ops) -> Result<(), &'static CStr> {
    const NO_ANSWER: &CStr = c"USB PD chip does not answer";

    if io.pd_hw(PdHw::Open) != 0 {
        return Err(c"USB PD chip is in use");
    }
    pd.open.set(true);
    back_to_5v(pd);
    for flag in [&pd.attached, &pd.detached, &pd.cut, &pd.refused, &pd.failed] {
        flag.set(false);
    }
    for int in [&pd.ma, &pd.offers, &pd.resets, &pd.idle, &pd.errors, &pd.rp] {
        int.set(0);
    }

    if io.pd_get16(REG_VID) != Ok(VID) || io.pd_get16(REG_PID) != Ok(PID) {
        // Not ours: leave it alone.
        io.pd_hw(PdHw::Close);
        pd.open.set(false);
        return Err(c"USB PD chip not found");
    }
    set_up(pd, io).map_err(|_| NO_ANSWER)?;
    if !pd.attached.get() {
        return Err(c"no USB-C charger on the CC pins");
    }

    // Every alert is masked now, so the line must be high.
    match io.pd_hw(PdHw::Line) {
        0 => {}
        1 => io.pd_locked(|| line_stuck(pd, io)),
        _ => return Err(c"USB PD chip has no interrupt"),
    }
    io.pd_locked(|| listen(io)).map_err(|_| NO_ANSWER)
}
