/**
 * @file    can.c
 * @brief   FDCAN driver for N32H473
 * 
 * Uses FDCAN1 peripheral.
 * CAN clock: PLL /6 = 240MHz /6 = 40MHz
 * 
 * Bit timing formula: CAN baud = FDCAN_CLK / (Prescaler * (TimeSeg1 + TimeSeg2 + 1))
 * With TimeSeg1=14, TimeSeg2=2: tq_total = 14+2+1 = 17
 *   Prescaler=47  →  40M / (47*17) ≈ 50k
 *   Prescaler=24  →  40M / (24*17) ≈ 100k (actually ~98k, use 23 for ~102k)
 *   Prescaler=19  →  40M / (19*17) ≈ 125k (actually ~124k)
 *   Prescaler=9   →  40M / (9*17)  ≈ 250k (actually ~261k, use 10 for ~235k)
 *   Prescaler=5   →  40M / (5*17)  ≈ 500k (actually ~470k, use 4 for ~588k)
 *   Prescaler=2   →  40M / (2*17)  ≈ 1M (actually ~1.18M)
 */

#include "n32h47x_48x.h"
#include "n32h47x_48x_conf.h"
#include <string.h>
#include "can.h"
#include "led.h"
#include "error.h"
#include "system.h"


// N32 FDCAN message RAM (must be in SRAM, 32-bit aligned)
static uint32_t FDCAN_ram[1024];
static FDCAN_MsgRamType can_msg_ram;

// Private variables
static FDCAN_InitType can_handle;
static uint32_t prescaler, sync_jump_width, time_seg1, time_seg2;
static uint32_t data_prescaler, data_sync_jump_width, data_time_seg1, data_time_seg2;
enum can_bus_state bus_state;
static uint8_t can_autoretransmit = ENABLE;
static uint8_t can_silent = 0;
static enum can_bitrate can_bitrate_setting = CAN_BITRATE_1000K;
static enum can_data_bitrate can_data_bitrate_setting = CAN_DATA_BITRATE_2M;
static can_txbuf_t txqueue = {0};

// Minimum time between two bus-off recovery attempts. Avoids hammering the
// peripheral when the bus stays faulty (e.g. shorted or no other node).
#define BUSOFF_RECOVERY_INTERVAL_MS 100

static uint32_t last_busoff_recovery = 0;

// A healthy bus drains the software queue as soon as the hardware TX FIFO
// has room. If that stops for this long without bus-off/INIT being reported,
// the TX path is stuck; reinitialize it instead of staying "silent" forever.
#define CAN_TX_STALL_TIMEOUT_MS 100

static uint32_t last_tx_progress_tick = 0;

// Remember an open host session across a soft reset. A watchdog/fault reset
// otherwise leaves the controller in the SLCAN "closed" state and the host,
// which saw no USB error, keeps sending frames that can never be transmitted.
// The linker script reserves .bss.NO_INIT for variables that survive reset.
#define CAN_SESSION_MAGIC     0x43414E32UL
#define CAN_SESSION_MAGIC_INV (~CAN_SESSION_MAGIC)

typedef struct {
    uint32_t magic;
    uint32_t magic_inv;
    uint8_t  bitrate;
    uint8_t  data_bitrate;
    uint8_t  silent;
    uint8_t  autoretransmit;
} can_session_cookie_t;

static can_session_cookie_t can_session_cookie
    __attribute__((section(".bss.NO_INIT")));

// Private functions
static ErrorStatus can_hw_start(void);
static void can_tx_flush(void);
static void can_check_busoff(void);
static void can_restart_controller(void);


// DLC code to byte count conversion
int8_t hal_dlc_code_to_bytes(uint32_t hal_dlc_code)
{
    switch (hal_dlc_code) {
        case FDCAN_DLC_BYTES_0:  return 0;
        case FDCAN_DLC_BYTES_1:  return 1;
        case FDCAN_DLC_BYTES_2:  return 2;
        case FDCAN_DLC_BYTES_3:  return 3;
        case FDCAN_DLC_BYTES_4:  return 4;
        case FDCAN_DLC_BYTES_5:  return 5;
        case FDCAN_DLC_BYTES_6:  return 6;
        case FDCAN_DLC_BYTES_7:  return 7;
        case FDCAN_DLC_BYTES_8:  return 8;
        case FDCAN_DLC_BYTES_12: return 12;
        case FDCAN_DLC_BYTES_16: return 16;
        case FDCAN_DLC_BYTES_20: return 20;
        case FDCAN_DLC_BYTES_24: return 24;
        case FDCAN_DLC_BYTES_32: return 32;
        case FDCAN_DLC_BYTES_48: return 48;
        case FDCAN_DLC_BYTES_64: return 64;
        default: return -1;
    }
}


// Initialize CAN peripheral settings, but don't start the peripheral
void can_init(void)
{
    // Configure CAN clock: PLL /6 = 40MHz
    RCC_ConfigFDCANPllClk(RCC_FDCAN_PLLSRC_DIV6);
    RCC_ConfigFDCANClksrc(RCC_FDCAN_CLKSRC_PLL);

    // Enable FDCAN1 clock
    RCC_EnableAPB1PeriphClk(RCC_APB1_PERIPH_FDCAN1, ENABLE);
    RCC_EnableAPB1PeriphReset(RCC_APB1_PERIPH_FDCAN1);

    // Enable GPIO clocks
    RCC_EnableAHB1PeriphClk(RCC_AHB_PERIPHEN_GPIOA |
                            RCC_AHB_PERIPHEN_GPIOB |
                            RCC_AHB_PERIPHEN_GPIOC, ENABLE);
    RCC_EnableAPB2PeriphClk(RCC_APB2_PERIPH_AFIO, ENABLE);

    GPIO_InitType gpio;
    GPIO_InitStruct(&gpio);

    // CAN Standby pin (PA0) - turn standby off (active low)
    // gpio.Pin = GPIO_PIN_0;
    // gpio.GPIO_Mode = GPIO_MODE_OUTPUT_PP;
    // gpio.GPIO_Pull = GPIO_PULL_DOWN;
    // gpio.GPIO_Slew_Rate = GPIO_SLEW_RATE_SLOW;
    // gpio.GPIO_Current = GPIO_DC_2mA;
    // gpio.GPIO_Alternate = 0;
    // GPIO_InitPeripheral(GPIOA, &gpio);
    // GPIO_WriteBits(GPIOA, GPIO_PIN_0, Bit_RESET); // STB = low (active)

    // CAN IO power (PC13) - enable CAN transceiver power
    // gpio.Pin = GPIO_PIN_13;
    // gpio.GPIO_Pull = GPIO_PULL_DOWN;
    // GPIO_InitPeripheral(GPIOC, &gpio);
    // GPIO_WriteBits(GPIOC, GPIO_PIN_13, Bit_SET);  // Power ON

    // FDCAN1_RX on PB12 (AF26), FDCAN1_TX on PB13 (AF25)
    // Note: N32 FDCAN1 TX and RX use DIFFERENT alternate function numbers!
    gpio.Pin = GPIO_PIN_12;
    gpio.GPIO_Mode = GPIO_MODE_INPUT;
    gpio.GPIO_Pull = GPIO_PULL_UP;
    gpio.GPIO_Slew_Rate = GPIO_SLEW_RATE_FAST;
    gpio.GPIO_Current = GPIO_DC_12mA;
    gpio.GPIO_Alternate = GPIO_AF_FDCAN1_RX;  // AF26
    GPIO_InitPeripheral(GPIOB, &gpio);

    gpio.Pin = GPIO_PIN_13;
    gpio.GPIO_Mode = GPIO_MODE_AF_PP;
    gpio.GPIO_Alternate = GPIO_AF_FDCAN1_TX;  // AF25
    GPIO_InitPeripheral(GPIOB, &gpio);

    // Build FDCAN init structure (no InitStruct function in N32 HAL — zero it out)
    memset(&can_handle, 0, sizeof(can_handle));

    // Default to 1M nominal, 2M data
    can_set_bitrate(CAN_BITRATE_1000K);
    can_set_data_bitrate(CAN_DATA_BITRATE_2M);

    can_handle.FrameFormat = FDCAN_FRAME_FD_BRS;
#ifdef CAN_LOOPBACK_TEST
    can_handle.Mode = FDCAN_MODE_INTERNAL_LOOPBACK;  // 自收发测试
#else
    can_handle.Mode = FDCAN_MODE_NORMAL;
#endif
    can_handle.AutoRetransmission = can_autoretransmit;
    can_handle.TransmitPause = DISABLE;
    can_handle.ProtocolException = DISABLE;

    // CAN bit timing (will be updated by can_set_bitrate)
    can_handle.Prescaler = 1;
    can_handle.SyncJumpWidth = 2;
    can_handle.TimeSeg1 = 34;
    can_handle.TimeSeg2 = 5;

    // CAN FD data bit timing
    can_handle.DataPrescaler = 1;
    can_handle.DataSyncJumpWidth = 1;
    can_handle.DataTimeSeg1 = 14;
    can_handle.DataTimeSeg2 = 5;

    // Message RAM configuration
    can_handle.MsgRamStrAddr = (uint32_t)FDCAN_ram;
    can_handle.MsgRamOffset = 0;
    can_handle.pMsgInfo = &can_msg_ram;

    // Filter: accept ALL frames via global filter (no per-ID filter needed)
    can_handle.StdFilterSize = 0;
    can_handle.ExtFilterSize = 0;
    can_handle.RxFifo0Size = CAN_RX_FIFO0_SIZE;
    can_handle.RxFifo0DataSize = FDCAN_DATA_BYTES_64;
    can_handle.RxFifo1Size = 0;
    can_handle.RxFifo1DataSize = FDCAN_DATA_BYTES_8;
    can_handle.RxBufferSize = 0;
    can_handle.RxBufferDataSize = FDCAN_DATA_BYTES_8;
    can_handle.TxBufferSize = 0;
    can_handle.TxBufferDataSize = FDCAN_DATA_BYTES_64;
    can_handle.TxFifoQueueSize = 8;
    can_handle.TxFifoQueueMode = FDCAN_TX_FIFO_MODE;
    can_handle.TxEventSize = 0;

    bus_state = OFF_BUS;
}


// Configure the peripheral with the current settings and leave init mode.
// Must be called right after FDCAN_DeInit().
static ErrorStatus can_hw_start(void)
{
    // Apply current bitrate settings
    can_handle.Prescaler = prescaler;
    can_handle.SyncJumpWidth = sync_jump_width;
    can_handle.TimeSeg1 = time_seg1;
    can_handle.TimeSeg2 = time_seg2;
    can_handle.DataPrescaler = data_prescaler;
    can_handle.DataSyncJumpWidth = data_sync_jump_width;
    can_handle.DataTimeSeg1 = data_time_seg1;
    can_handle.DataTimeSeg2 = data_time_seg2;
    can_handle.AutoRetransmission = can_autoretransmit;

    // Initialize FDCAN
    if (FDCAN_Init(FDCAN1, &can_handle) != SUCCESS)
    {
        return ERROR;
    }

    // Global filter: accept all standard+extended frames into RX FIFO0
    FDCAN_ConfigGlobalFilter(FDCAN1,
        FDCAN_ACCEPT_STD_IN_RX_FIFO0, FDCAN_ACCEPT_EXT_IN_RX_FIFO0,
        FDCAN_FILTER_STD_REMOTE, FDCAN_FILTER_EXT_REMOTE);

    // Configure timestamp
    FDCAN_ConfigTSPrescaler(FDCAN1, FDCAN_TIMESTAMP_PRESC_16);
    FDCAN_Config_TS(FDCAN1, FDCAN_TIMESTAMP_DISABLE);

    // Configure Tx delay compensation for CAN FD
    FDCAN_ConfigTxDelayCompensation(FDCAN1, can_handle.DataTimeSeg1, can_handle.DataTimeSeg1);
    FDCAN_EnableTxDelayCompensation(FDCAN1);

    // Start FDCAN
    FDCAN_Start(FDCAN1);

    return SUCCESS;
}


// Drop all frames waiting in the software TX queue
static void can_tx_flush(void)
{
    txqueue.head = 0;
    txqueue.tail = 0;
}

// Restart the controller while keeping the channel logically open.
static void can_restart_controller(void)
{
    // Run exactly the same close -> open sequence a host gets from C then O.
    // In particular can_enable() performs its own FDCAN_DeInit() before
    // FDCAN_Init(); the extra reset made the difference between an internal
    // restart that left the TX FIFO unusable and a working manual reopen.
    if (bus_state == ON_BUS)
    {
        FDCAN_Stop(FDCAN1);
        FDCAN_DeInit(FDCAN1);
        can_tx_flush();
        bus_state = OFF_BUS;
    }
    can_enable();
}


// Start the CAN peripheral
void can_enable(void)
{
    if (bus_state == OFF_BUS)
    {
        // De-init first to clear state
        FDCAN_DeInit(FDCAN1);

        can_tx_flush();

        if (can_hw_start() != SUCCESS)
        {
            error_assert(ERR_PERIPHINIT);
            bus_state = OFF_BUS;
            return;
        }

        bus_state = ON_BUS;
        last_tx_progress_tick = system_get_ticks();
        can_session_cookie.bitrate = (uint8_t)can_bitrate_setting;
        can_session_cookie.data_bitrate = (uint8_t)can_data_bitrate_setting;
        can_session_cookie.silent = can_silent;
        can_session_cookie.autoretransmit = can_autoretransmit;
        can_session_cookie.magic_inv = CAN_SESSION_MAGIC_INV;
        can_session_cookie.magic = CAN_SESSION_MAGIC;
        led_blue_on();
    }
}

// After a soft reset, resume a session that the host had already opened.
// An explicit SLCAN "C" clears the cookie above, so closing the channel
// remains persistent.
void can_auto_resume(void)
{
    if ((bus_state != OFF_BUS) ||
        (can_session_cookie.magic != CAN_SESSION_MAGIC) ||
        (can_session_cookie.magic_inv != CAN_SESSION_MAGIC_INV))
    {
        return;
    }

    // Restore the configuration the host had applied before the reset,
    // otherwise the channel would reopen at the power-on defaults and the
    // host could no longer change it once ON_BUS.
    enum can_bitrate bitrate = (enum can_bitrate)can_session_cookie.bitrate;
    enum can_data_bitrate data_bitrate =
        (enum can_data_bitrate)can_session_cookie.data_bitrate;

    if (((unsigned)bitrate >= (unsigned)CAN_BITRATE_INVALID) ||
        ((data_bitrate != CAN_DATA_BITRATE_2M) &&
         (data_bitrate != CAN_DATA_BITRATE_5M)))
    {
        // Corrupt cookie: drop the session instead of resuming with bad timing.
        can_disable();
        return;
    }

    can_set_bitrate(bitrate);
    can_set_data_bitrate(data_bitrate);
    can_set_silent(can_session_cookie.silent ? 1 : 0);
    can_set_autoretransmit(can_session_cookie.autoretransmit ? ENABLE : DISABLE);
    can_enable();
}


// Disable the CAN peripheral
void can_disable(void)
{
    can_session_cookie.magic = 0;
    can_session_cookie.magic_inv = 0;

    if (bus_state == ON_BUS)
    {
        FDCAN_Stop(FDCAN1);
        FDCAN_DeInit(FDCAN1);
        // Do not replay frames that were queued for the old configuration
        can_tx_flush();
        bus_state = OFF_BUS;
        led_green_on();
    }
}


// The controller sets CCCR.INIT when it goes bus-off (no ACK, wiring fault,
// wrong bitrate, ...). Unless INIT is cleared it never comes back on the bus,
// which looks like a dead device from the host side.
static void can_check_busoff(void)
{
    if (bus_state != ON_BUS)
        return;

    uint8_t bus_off = (FDCAN1->PSR & FDCAN_PSR_BO) ? 1 : 0;
    uint8_t stuck_init = (FDCAN1->CCCR & FDCAN_CCCR_INIT) ? 1 : 0;

    if (!bus_off && !stuck_init)
        return;

    uint32_t now = system_get_ticks();
    if ((now - last_busoff_recovery) < BUSOFF_RECOVERY_INTERVAL_MS)
        return;
    last_busoff_recovery = now;

    error_assert(bus_off ? ERR_CAN_BUSOFF : ERR_PERIPHINIT);

    // Frames queued while the bus was down are stale: drop them instead of
    // replaying a backlog once the bus recovers.
    can_tx_flush();

    can_restart_controller();
}


// Set the CAN FD data bitrate
void can_set_data_bitrate(enum can_data_bitrate bitrate)
{
    if (bus_state == ON_BUS) return;

    can_data_bitrate_setting = bitrate;

    switch (bitrate) {
        case CAN_DATA_BITRATE_2M:
            data_prescaler = 1;
            data_sync_jump_width = 1;
            data_time_seg1 = 15;
            data_time_seg2 = 4; // 采样点：（1+15）/（1+15+4）≈ 0.8
            break;
        case CAN_DATA_BITRATE_5M:
        default:
            data_prescaler = 1;
            data_sync_jump_width = 1;
            data_time_seg1 = 5;
            data_time_seg2 = 2; // 采样点：（1+5）/（1+5+2）≈ 0.75
            break;
    }
    led_green_on();
}


// Set the CAN bitrate
void can_set_bitrate(enum can_bitrate bitrate)
{
    if (bus_state == ON_BUS) return;

    can_bitrate_setting = bitrate;

    // CAN clock = 40MHz. Formula: baud = 40M / (prescaler * (TimeSeg1+TimeSeg2+1))
    switch (bitrate) {
        case CAN_BITRATE_10K: // 40M / (100*(34+5+1)) ≈ 10k
            prescaler = 100;
            sync_jump_width = 2;
            time_seg1 = 31;
            time_seg2 = 8; // 采样点：（1+31）/（1+31+8）≈ 0.8
            break;
        case CAN_BITRATE_20K:
            prescaler = 50;
            sync_jump_width = 2;
            time_seg1 = 31;
            time_seg2 = 8;
            break;
        case CAN_BITRATE_50K:
            prescaler = 20;
            sync_jump_width = 2;
            time_seg1 = 31;
            time_seg2 = 8;
            break;
        case CAN_BITRATE_83_3K:
            prescaler = 12;
            sync_jump_width = 2;
            time_seg1 = 31;
            time_seg2 = 8;
            break;
        case CAN_BITRATE_100K:
            prescaler = 10;
            sync_jump_width = 2;
            time_seg1 = 31;
            time_seg2 = 8;
            break;
        case CAN_BITRATE_125K:
            prescaler = 8;
            sync_jump_width = 2;
            time_seg1 = 31;
            time_seg2 = 8;
            break;
        case CAN_BITRATE_250K:
            prescaler = 4;
            sync_jump_width = 2;
            time_seg1 = 31;
            time_seg2 = 8;
            break;
        case CAN_BITRATE_500K:
            prescaler = 2;
            sync_jump_width = 2;
            time_seg1 = 31;
            time_seg2 = 8;
            break;
        case CAN_BITRATE_750K:
            prescaler = 2; // 40M / (2*(22+5+1)) ≈ 740.7k
            sync_jump_width = 2;
            time_seg1 = 21;
            time_seg2 = 5;
            break;
        case CAN_BITRATE_1000K:
        default:
            prescaler = 1;
            sync_jump_width = 2;
            time_seg1 = 31;
            time_seg2 = 8;
            break;
    }
    led_green_on();
}


// Set CAN peripheral to silent mode
void can_set_silent(uint8_t silent)
{
    if (bus_state == ON_BUS) return;

    can_silent = silent ? 1 : 0;

    if (can_silent) {
        can_handle.Mode = FDCAN_MODE_BUS_MONITORING;
    } else {
        can_handle.Mode = FDCAN_MODE_NORMAL;
    }
    led_green_on();
}


// Enable/disable automatic retransmission
void can_set_autoretransmit(uint8_t autoretransmit)
{
    if (bus_state == ON_BUS) return;

    can_autoretransmit = autoretransmit;
    led_green_on();
}


// Send a message on the CAN bus. Called from USB ISR.
uint32_t can_tx(FDCAN_TxHeaderType *tx_msg_header, uint8_t *tx_msg_data)
{
    // Check if TX queue is full
    if (((txqueue.head + 1) % TXQUEUE_LEN) == txqueue.tail)
    {
        error_assert(ERR_FULLBUF_CANTX);
        return 1; // Error
    }

    // Convert DLC to bytes
    uint32_t len = hal_dlc_code_to_bytes(tx_msg_header->DataLength);
    if (len > TXQUEUE_DATALEN)
        return 1;

    // Save header to circular buffer
    txqueue.header[txqueue.head] = *tx_msg_header;

    // Copy data to circular buffer
    for (uint8_t i = 0; i < len; i++)
    {
        txqueue.data[txqueue.head][i] = tx_msg_data[i];
    }

    // Advance head pointer
    txqueue.head = (txqueue.head + 1) % TXQUEUE_LEN;

    return 0; // OK
}


// Receive a CAN message from RX FIFO 0
uint32_t can_rx(FDCAN_RxHeaderType *rx_msg_header, uint8_t *rx_msg_data)
{
    // Read from Rx FIFO 0, index 0 (oldest message)
    return FDCAN_GetRxMsg(FDCAN1, FDCAN_RX_FIFO0, rx_msg_header, rx_msg_data);
}


// Check if CAN message is pending in RX FIFO
uint8_t is_can_msg_pending(uint8_t fifo)
{
    return (FDCAN_GetRxFifoFillLevel(FDCAN1, fifo) > 0);
}


// Process data from CAN TX circular buffer
void can_process(void)
{
    can_check_busoff();

    // RX FIFO 0 overflowed (main loop could not drain it fast enough)
    if (FDCAN_GetFlag(FDCAN1, FDCAN_FLAG_RX_FIFO0_MESSAGE_LOST) == SET)
    {
        FDCAN_ClearFlag(FDCAN1, FDCAN_FLAG_RX_FIFO0_MESSAGE_LOST);
        error_assert(ERR_CANRXFIFO_OVERFLOW);
    }

    uint8_t made_progress = 0;
    while ((txqueue.tail != txqueue.head) &&
           (FDCAN_GetTxFifoFreeLevel(FDCAN1) > 0))
    {
        // Transmit from queue
        if (FDCAN_AddMsgToTxFifoQ(FDCAN1,
                                   &txqueue.header[txqueue.tail],
                                   txqueue.data[txqueue.tail]) == SUCCESS)
        {
            // Advance tail pointer
            txqueue.tail = (txqueue.tail + 1) % TXQUEUE_LEN;
            made_progress = 1;
        }
        else
        {
            // Transmission failed, stay on this buffer
            error_assert(ERR_CAN_TXFAIL);
            break;
        }
    }

    if (bus_state == ON_BUS)
    {
        uint32_t now = system_get_ticks();
        // No ACK / wiring fault / wrong bitrate makes the controller count TX
        // errors and eventually go bus-off. Reaching bus-off can take longer
        // than the stall timeout at low bitrates, so while the controller is
        // in an error state let can_check_busoff() own the recovery and report
        // ERR_CAN_BUSOFF instead of resetting it here every timeout.
        uint8_t in_error_state =
            ((FDCAN1->PSR & (FDCAN_PSR_EW | FDCAN_PSR_EP | FDCAN_PSR_BO)) != 0);

        if ((txqueue.tail == txqueue.head) || made_progress)
        {
            last_tx_progress_tick = now;
        }
        else if (!in_error_state &&
                 ((now - last_tx_progress_tick) >= CAN_TX_STALL_TIMEOUT_MS))
        {
            // The TX FIFO is full, or FDCAN_AddMsgToTxFifoQ keeps failing,
            // even though the controller reports no error state.
            // Drop stale frames just like bus-off recovery and restart.
            error_assert(ERR_CAN_TXSTUCK);
            can_tx_flush();
            can_restart_controller();
            last_tx_progress_tick = system_get_ticks();
        }
    }
}
