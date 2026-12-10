/**
 * @file    dfu.h
 * @brief   Enter the N32H473 ROM ISP (USB DFU) bootloader
 */

#ifndef _DFU_H
#define _DFU_H

#include <stdint.h>

// Checked at the very start of main(), before any peripheral is initialised:
// if the previous run armed a jump, enter the ROM ISP instead of starting the
// application.
void dfu_early_check(void);

// Arm the jump and reset the chip (the jump itself happens in
// dfu_early_check() after the reset, when the peripherals are back in their
// reset state). Does not return.
void dfu_request(void) __attribute__((noreturn));

#endif // _DFU_H
