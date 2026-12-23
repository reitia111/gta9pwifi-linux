/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Touch report of the ICNL9951R, as read by Samsung's driver:
 *   byte 1, low four bits: number of fingers
 *   from byte 3, five bytes for each finger:
 *     0: event (low four bits), finger id (high four bits)
 *     1: bits 8-11 of x (low four bits), bits 8-11 of y (high four bits)
 *     2: bits 0-7 of x
 *     3: bits 0-7 of y
 *     4: pressure
 */
#ifndef CTS_TOUCH_9951R_H
#define CTS_TOUCH_9951R_H

#define CTS_9951R_FIRST_FINGER  3
#define CTS_9951R_FINGER_SIZE   5

static inline unsigned int cts_9951r_finger_count(const unsigned char *report)
{
    return report[1] & 0x0f;
}

static inline void cts_9951r_finger(const unsigned char *report, unsigned int i,
        unsigned int *id, unsigned int *event, unsigned int *x,
        unsigned int *y, unsigned int *pressure)
{
    const unsigned char *p = report + CTS_9951R_FIRST_FINGER + i * CTS_9951R_FINGER_SIZE;

    *event = p[0] & 0x0f;
    *id = p[0] >> 4;
    *x = (p[1] & 0x0f) << 8 | p[2];
    *y = (p[1] & 0xf0) << 4 | p[3];
    *pressure = p[4];
}

#endif
