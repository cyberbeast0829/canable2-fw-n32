/**
 * @file    dfu.c
 * @brief   Enter the N32H473 ROM ISP (USB DFU) bootloader
 *
 * The ROM ISP in system memory is normally entered by strapping the BOOT pin
 * at power-on. Doing it from the running application works the same way as
 * robot_mc's enter_dfu_mode: arm a cookie that survives a soft reset, reset
 * the chip, and - before any peripheral is initialised - rebuild the state the
 * boot ROM expects, then jump to it.
 *
 * The jump cannot be made directly from the application: USB, CAN, clocks,
 * NVIC and the flash cache are all in application state, and the boot ROM
 * assumes the reset state.
 */

#include "n32h47x_48x.h"
#include "n32h47x_48x_conf.h"
#include "n32h47x_48x_flash.h"
#include "n32h47x_48x_iwdg.h"
#include "n32h47x_48x_rcc.h"
#include "dfu.h"


// Cookie in RAM that survives the NVIC_SystemReset() in dfu_request(). The
// section is NOLOAD in the linker script, so the startup code does not zero it.
static uint32_t dfu_cookie __attribute__((section(".bss.NO_INIT")));

#define DFU_COOKIE_ARMED    0xDEADBEEFU
#define DFU_COOKIE_TAKEN    0xCAFEFEEDU

// ROM ISP (system memory) entry point and its initial stack pointer. The
// stack pointer differs between boot ROM V1.0 and V1.1.
#define ROM_ISP_ENTRY       0x1FFF01A1UL
#define ROM_ISP_SP_V10      0x200024A8UL
#define ROM_ISP_SP_V11      0x200024C0UL

// Address of the boot ROM's NVR read helper and of the NVR word that holds the
// boot ROM version, used to pick the matching interrupt vectors below.
#define ROM_GET_NVR_ADDR    0x1FFF02A5UL
#define ROM_NVR_BOOT_VER    0x1FFF37A8UL

// The boot ROM does not bring a usable vector table with it, so one is built in
// SRAM before the jump: the top of the 144 KB SRAM minus one 512-byte table,
// exactly where robot_mc's enter_dfu_mode puts it. The linker script keeps the
// application (and its stack) below this area.
#define ROM_ISP_VECTORS     0x20023E00UL
#define ROM_ISP_VECTOR_LEN  128UL

typedef uint32_t (*rom_get_nvr_t)(uint32_t addr, uint8_t *buf, uint32_t len);


// First word of the boot ROM's NVR (0x11 identifies boot ROM V1.1). The ROM
// helper is callable from the application clock; robot_mc relies on that too.
static uint32_t read_boot_rom_nvr(void)
{
    uint8_t nvr[8] = {0};

    ((rom_get_nvr_t)ROM_GET_NVR_ADDR)(ROM_NVR_BOOT_VER, nvr, sizeof(nvr));

    return (uint32_t)nvr[0]
        | ((uint32_t)nvr[1] << 8)
        | ((uint32_t)nvr[2] << 16)
        | ((uint32_t)nvr[3] << 24);
}


// Switch the chip to the internal HSI with the PLL and bus dividers at their
// reset values, which is the clocking the boot ROM expects.
static void rom_isp_clock_hsi(void)
{
    uint32_t timeout = 1000000UL;

    RCC_DeInit();

    RCC_EnableHsi(ENABLE);
    if (RCC_WaitHsiStable() != SUCCESS)
        return;

    FLASH_PrefetchBufSet(FLASH_PrefetchBuf_EN);
    FLASH_SetLatency(FLASH_LATENCY_0);

    RCC_ConfigHclk(RCC_SYSCLK_DIV1);
    RCC_ConfigPclk2(RCC_HCLK_DIV1);
    RCC_ConfigPclk1(RCC_HCLK_DIV1);

    // PLLCTRL must be in its reset state before HSI can be selected
    RCC->PLLCTRL |= 0x00040000UL;

    RCC_ConfigSysclk(RCC_SYSCLK_SRC_HSI);
    while ((RCC_GetSysclkSrc() != RCC_CFG_SCLKSTS_HSI) && (--timeout))
        ;
}


static void jump_to_rom_isp(void) __attribute__((noinline));


static void jump_to_rom_isp(void)
{
    volatile uint32_t *vectors = (volatile uint32_t *)ROM_ISP_VECTORS;
    uint8_t boot_rom_v11;
    uint32_t sp = ROM_ISP_SP_V10;
    uint32_t timeout;

    // The table goes into the top of the 144 KB SRAM. If that memory is not
    // present, the store below faults and the fault handler resets the chip -
    // much better than jumping into a boot ROM whose vector table is garbage.
    vectors[ROM_ISP_VECTOR_LEN - 1] = 0xA5A5A5A5UL;
    if (vectors[ROM_ISP_VECTOR_LEN - 1] != 0xA5A5A5A5UL)
        return;

    for (uint32_t i = 0; i < ROM_ISP_VECTOR_LEN; i++)
        vectors[i] = 0;

    // The boot ROM was not built for this cache configuration
    FLASH_iCacheCmd(FLASH_iCache_DIS);
    FLASH_iCacheRST();

    // Only the interrupts the ROM ISP itself uses are populated; everything
    // else stays zero and is never taken (a reset leaves every peripheral,
    // and therefore every interrupt source, disabled).
    boot_rom_v11 = ((uint8_t)read_boot_rom_nvr() == 0x11);
    if (boot_rom_v11)                // boot ROM V1.1
    {
        sp = ROM_ISP_SP_V11;
        vectors[SysTick_IRQn + 16]   = 0x1FFF2F15UL;
        vectors[USART3_IRQn + 16]    = 0x1FFF2F95UL;
        vectors[USB_FS_LP_IRQn + 16] = 0x1FFF3095UL;
    }
    else                             // boot ROM V1.0
    {
        vectors[SysTick_IRQn + 16]   = 0x1FFF2D31UL;
        vectors[USART3_IRQn + 16]    = 0x1FFF2DB1UL;
        vectors[USB_FS_LP_IRQn + 16] = 0x1FFF2EB1UL;
    }

    // From here on no interrupt may be taken through the application's vector
    // table while the clocks are being torn down
    __disable_irq();

    // A DFU session outlives the application watchdog period. The IWDG cannot
    // be stopped once started, so give it the longest period it allows:
    // 4096 * 256 / 32 kHz (~33 s).
    IWDG_WriteConfig(IWDG_WRITE_ENABLE);
    IWDG_SetPrescalerDiv(IWDG_PRESCALER_DIV256);
    IWDG_CntReload(0xFFF);
    timeout = 100000UL;
    while ((IWDG_GetStatus(IWDG_PVU_FLAG) == SET) && (--timeout))
        ;
    timeout = 100000UL;
    while ((IWDG_GetStatus(IWDG_CRVU_FLAG) == SET) && (--timeout))
        ;
    IWDG_WriteConfig(IWDG_WRITE_DISABLE);
    IWDG_ReloadKey();

    rom_isp_clock_hsi();

    SCB->VTOR = ROM_ISP_VECTORS;
    __DSB();
    __ISB();

    // From here on the boot ROM owns the stack: nothing may touch the
    // application stack again, so the entry point is called last
    void (*const rom_entry)(void) = (void (*)(void))ROM_ISP_ENTRY;

    __set_MSP(sp);
    __enable_irq();

    rom_entry();

    for (;;)
        ;
}


void dfu_early_check(void)
{
    if (dfu_cookie != DFU_COOKIE_ARMED)
        return;

    // Consume the cookie first: if the boot ROM cannot stay up (e.g. it is
    // reset back to the application), the device must not bounce into it
    // again forever.
    dfu_cookie = DFU_COOKIE_TAKEN;

    jump_to_rom_isp();
}


void dfu_request(void)
{
    dfu_cookie = DFU_COOKIE_ARMED;

    // The jump needs the reset state, and the reset also drops the USB
    // connection so the host sees the DFU device appear on re-enumeration
    NVIC_SystemReset();

    for (;;)
        ;
}
