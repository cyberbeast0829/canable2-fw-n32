/**
 * @file    main.c
 * @brief   CANable2 firmware main entry point (N32H473 port)
 *
 * USB-to-CAN bridge firmware implementing slcan protocol.
 *   - Receives slcan ASCII commands via USB CDC
 *   - Parses and transmits CAN/CANFD frames
 *   - Receives CAN/CANFD frames and sends them as slcan ASCII via USB
 */

#include "n32h47x_48x.h"
#include "n32h47x_48x_conf.h"
#include "system.h"
#include "can.h"
#include "slcan.h"
#include "led.h"
#include "error.h"
#include "printf.h"
#include "usbd_cdc_if.h"
#include "dfu.h"

// Firmware identification
char* fw_id = GIT_VERSION " " GIT_REMOTE "\r";

// SLCAN receive buffer
uint8_t slcan_str[SLCAN_MTU];
uint8_t slcan_str_index = 0;

// Max CAN frames moved to USB per loop pass. Draining several frames keeps
// the (small) hardware RX FIFO from overflowing under load, while the bound
// guarantees the USB side is serviced regularly.
#define CAN_RX_BURST_MAX    16


int main(void)
{
    // Must run before any peripheral is initialised: if the previous run asked
    // for the DFU bootloader, this resets the chip state and jumps to it.
    dfu_early_check();

    // Initialize peripherals
    system_init();
    can_init();
    led_init();
    usb_init();

    // Power-on blink sequence
    led_blue_blink(2);

    // A reset while the host had the channel open must not leave the bridge
    // permanently silent just because the host never re-sends "O".
    can_auto_resume();

    // Storage for CAN RX message
    FDCAN_RxHeaderType rx_msg_header;
    uint8_t rx_msg_data[64] = {0};
    uint8_t msg_buf[SLCAN_MTU];

    while (1)
    {
        system_watchdog_feed();

        led_process();
        can_process();
        cdc_process();

        // Drain the CAN RX FIFO (bounded, so USB keeps being serviced)
        uint8_t processed = 0;
        while (processed < CAN_RX_BURST_MAX &&
               is_can_msg_pending(FDCAN_RX_FIFO0))  // RX FIFO 0
        {
            // Read CAN frame
            if (can_rx(&rx_msg_header, rx_msg_data) != SUCCESS)
                break;

            // Parse frame into SLCAN ASCII format
            int32_t msg_len = slcan_parse_frame(msg_buf, &rx_msg_header, rx_msg_data);

            // Transmit via USB CDC
            if (msg_len > 0)
            {
                cdc_transmit(msg_buf, msg_len);
            }

            processed++;
        }
    }
}
