# CANable 2.0 Firmware

This repository contains sources for the slcan CANable 2.0 firmware. This firmware implements non-standard slcan commands to support CANFD messaging alongside a LAWICEL-style command set.

## Supported Commands

- `O` - Open channel 
- `C` - Close channel 
- `S0` - Set nominal bitrate to 10k
- `S1` - Set nominal bitrate to 20k
- `S2` - Set nominal bitrate to 50k
- `S3` - Set nominal bitrate to 100k
- `S4` - Set nominal bitrate to 125k
- `S5` - Set nominal bitrate to 250k
- `S6` - Set nominal bitrate to 500k
- `S7` - Set nominal bitrate to 750k
- `S8` - Set nominal bitrate to 1M
- `S9` - Set nominal bitrate to 83.3k
- `Y2` - Set data bitrate to 2M (CANFD only) (default)
- `Y5` - Set data bitrate to 5M (CANFD only)
- `M0` - Set mode to normal mode (default)
- `M1` - Set mode to silent mode
- `A0` - Disable automatic retransmission 
- `A1` - Enable automatic retransmission (default)
- `tIIILDD...` - Transmit data frame (Standard ID) [ID, length, data]
- `TIIIIIIIILDD...` - Transmit data frame (Extended ID) [ID, length, data]
- `RIIIIIIIIL` - Transmit remote frame (Extended ID) [ID, length]
- `rIIIL` - Transmit remote frame (Standard ID) [ID, length]
- `dIIILDD...` - Transmit CAN FD standard ID (no BRS) [ID, length]
- `DIIIIIIIILDD...` - Transmit CAN FD extended ID (no BRS) [ID, length]
- `bIIILDD...` - Transmit CAN FD BRS standard ID [ID, length]
- `BIIIIIIIILDD...` - Transmit CAN FD extended ID [ID, length]

- `V` - Returns firmware version and remote path as a string
- `E` - Returns error register
- `F` - Enter the ROM USB DFU bootloader (no parameters; see below)

Note: CANFD message lengths are as follows (expressed in hexadecimal):
- `0-8`: Same as standard CAN
- `9`: Length = 12
- `A`: Length = 16
- `B`: Length = 20
- `C`: Length = 24
- `D`: Length = 32
- `E`: Length = 48
- `F`: Length = 64

Note: Channel configuration commands must be sent before opening the channel. The channel must be opened before transmitting frames.

This firmware currently does not provide any ACK/NACK feedback for serial commands.

## Robustness

- Bus-off is recovered automatically: the controller re-enters normal operation and stale TX frames are dropped. The event is reported as bit 7 (`ERR_CAN_BUSOFF`) of the `E` error register.
- If the software TX queue stops making progress while the controller reports
  no error state (for example a TX FIFO left full after a node power-cycle), the
  controller is reinitialized after 100 ms and stale frames are dropped. This is
  reported as bit 8 (`ERR_CAN_TXSTUCK`) of the `E` error register.
- The CAN RX FIFO is drained in bursts so it does not overflow while USB is busy, and message loss is reported as `ERR_CANRXFIFO_OVERFLOW`.
- USB CDC buffering is reset on USB reset/re-enumeration, so a reset during an in-flight transfer cannot wedge the device→host direction.
- An independent watchdog (≈3 s) and reset-on-fault handlers prevent a stuck firmware from requiring a power cycle.
- If the firmware is reset while the host has the channel open, the open
  session is resumed automatically after boot with its previous bitrate, data
  bitrate, silent and auto-retransmit settings. An explicit `C` clears this
  state, so closing the channel still persists across a reset.

## Building

Firmware builds with GCC. Specifically, you will need gcc-arm-none-eabi, which
is packaged for Windows, OS X, and Linux on
[Launchpad](https://launchpad.net/gcc-arm-embedded/+download). Download for your
system and add the `bin` folder to your PATH.

Your Linux distribution may also have a prebuilt package for `arm-none-eabi-gcc`, check your distro's repositories to see if a build exists. Simply compile by running `make`. 

## Flashing with the Bootloader

Flash `build/canable2-n32-<version>.hex` with the Nations MCU Download Tool. The device can be put into the bootloader either by pressing the BOOT button at power-up or with the `F` command from a running firmware - see [v2.0 DFU Bootloader Instructions](#v20-dfu-bootloader-instructions) below. Unplug/replug the device after flashing and your CANable will be up and running.

## v2.0 DFU Bootloader Instructions

To upgrade the firmware of the CANable2-BL adapter via USB, follow the steps below:

1. **Enter the bootloader.** Either power the device with the BOOT pad held down (short it to 3.3V while plugging in the USB cable; the blue LED stays dim), or - with the firmware already running - send a lone `F` (no parameters) over the serial port:

   ```
   printf 'F\r' > /dev/ttyACM0     # or type F + Enter in any serial terminal
   ```

   The PC then recognizes a DFU device named `Nationstech DFU` (VID:PID `19F5:4537`, USB DFU class).
2. **Flash the firmware.** Flash `build/canable2-n32-<version>.hex` with the Nations MCU Download Tool.
3. **Return to normal operation.** Unplug/replug the device - it will boot into the newly flashed firmware.

`F` produces no response: the USB connection is dropped as part of the reset and the device re-enumerates as a DFU device, so a serial terminal has to be reopened after flashing.

### How the ROM DFU hand-off works

The bootloader is the one in the chip's system memory, i.e. exactly what the BOOT pad selects. `F` requests it with a cookie in RAM that survives a soft reset, and the jump is executed at the very start of `main()`, before any peripheral is initialised:

- the boot ROM expects its own vector table at the top of SRAM (`0x20023E00` on the 144 KB part), so that area is reserved in the linker script and filled in right before the jump. If those stores fail, the jump is skipped and the application keeps running.
- the interrupt vectors and the initial stack pointer differ between boot ROM V1.0 and V1.1, so the version word is read through the ROM's NVR helper.
- the IWDG cannot be stopped once started; its period is widened to the maximum (~33 s at 32 kHz LSI) just before the jump so the boot ROM has time to take over. The boot ROM then keeps the watchdog from resetting the chip (verified: the device stays in DFU for minutes while idle).

A device that does not enumerate any more still has to be recovered with the BOOT pad or SWD.


## License

See LICENSE.md
