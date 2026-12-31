/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Between cx25890h_main.c and the fast charging in Rust. The structs and lists are the same as in fc.rs, field by field, and
 * the numbers below are checked there as well. C reads and writes the state with READ_ONCE() and WRITE_ONCE() only.
 */
#ifndef CX25890H_FC_H
#define CX25890H_FC_H

struct fc_pd {
	int want_mv, ask_mv, ask_ma, mv, ma, tx_id, rx_id, rp, resets, idle, errors, offers;
	int offer[7];
	bool open, attached, detached, cut, polling, sending, refused, accepted, failed;
};

struct cx_fast {
	const char *why, *step;
	s64 plugged, retry_at, blocked, started, polled, changed, board_changed, care_until, low_since;
	int lost, pulled, plug, started_plug;
	int old_iin, old_ichg, old_vindpm;
	int iin, ichg, iin_max, ichg_max, iin_min, ichg_min;
	int avg, slow, soc, target, level, set;
	int no_reading, nearly_full;
	int temp, uv, ua, board, vbus, ichgr, dpm, type, trace_last;
	struct fc_pd pd;
	bool active, asked, on, dirty, tried, tripped, abort, quiet, gone, gap, no_watchdog, care, low, qc, screen;
};

static_assert(sizeof(struct fc_pd) == 88 && offsetof(struct fc_pd, offer) == 48 && offsetof(struct fc_pd, failed) == 84);
static_assert(sizeof(struct cx_fast) == 312 && offsetof(struct cx_fast, lost) == 88 && offsetof(struct cx_fast, set) == 160);
static_assert(offsetof(struct cx_fast, pd) == 208 && offsetof(struct cx_fast, active) == 296 &&
	      offsetof(struct cx_fast, screen) == 310);

struct fc_gauge {
	int temp, uv, ua;
};

enum fc_param { FC_FAST, FC_FAST_S, FC_LOOK, FC_QC, FC_TEST_TEMP, FC_ARM, FC_STOPPED, FC_ONLINE, FC_SCREEN };
enum fc_pd_hw { FC_PD_OPEN, FC_PD_LINE, FC_PD_STUCK, FC_PD_POLL, FC_PD_QUIET, FC_PD_CLOSE };
enum fc_usb { FC_USB_HOST, FC_USB_DETACH, FC_USB_DETACHED_HOST, FC_USB_ATTACH };
enum fc_log {
	FC_LOG_LOOKING, FC_LOG_DETECTED, FC_LOG_TRACE, FC_LOG_ON, FC_LOG_ENDED, FC_LOG_STUCK_5V, FC_LOG_BACK,
	FC_LOG_HARD_RESET, FC_LOG_CUT, FC_LOG_NO_LIMIT, FC_LOG_OFFERS
};
enum fc_trace {
	FC_TRACE_BEGIN, FC_TRACE_STATUS, FC_TRACE_MV, FC_TRACE_LIMIT, FC_TRACE_DETECT, FC_TRACE_GREETING, FC_TRACE_RESET,
	FC_TRACE_ASK
};

/* What each one does is written in fc.rs. The int results are values, or errors below 0. */
struct fc_ops {
	void *ctx;
	int (*read)(void *ctx, u32 reg);
	int (*update)(void *ctx, u32 reg, u32 mask, u32 bits);
	int (*feed)(void *ctx);
	int (*idle_watchdog)(void *ctx);
	int (*pd_read)(void *ctx, u32 reg, u32 size);
	int (*pd_write)(void *ctx, u32 reg, u32 val, u32 size);
	int (*pd_read_block)(void *ctx, u32 reg, u8 *buf, u32 len);
	int (*pd_write_block)(void *ctx, u32 reg, const u8 *buf, u32 len);
	void (*pd_lock)(void *ctx);
	void (*pd_unlock)(void *ctx);
	int (*pd_hw)(void *ctx, enum fc_pd_hw what);
	int (*usb)(void *ctx, enum fc_usb what);
	void (*sleep)(void *ctx, u32 ms);
	s64 (*now_ms)(void *ctx);
	s64 (*boot_s)(void *ctx);
	int (*gauge)(void *ctx, struct fc_gauge *gauge);
	int (*zone)(void *ctx, u32 which, int *mc);
	int (*param)(void *ctx, enum fc_param what);
	void (*check_power)(void *ctx);
	void (*log)(void *ctx, enum fc_log what, int val);
	void (*trace)(void *ctx, enum fc_trace what, int val);
};

/* All but the last three are called with cx->lock held. */
bool fc_work(struct cx_fast *f, const struct fc_ops *io);
bool fc_poll(struct cx_fast *f, const struct fc_ops *io);
int fc_stop(struct cx_fast *f, const struct fc_ops *io, bool last);
void fc_close(struct cx_fast *f, const struct fc_ops *io);
void fc_new_plug(struct cx_fast *f, const struct fc_ops *io);
bool fc_pd_interrupt(struct cx_fast *f, const struct fc_ops *io);
void fc_pd_poll(struct cx_fast *f, const struct fc_ops *io);

#endif
