---
paths: "{src,include}/hardware.{cpp,h}"
description: Hardware abstraction patterns (nRF52840 + ESP32-S3)
---
# Hardware Module Guidelines

## I2C Architecture

```
MCU (nRF52840 default pins / ESP32-S3 SDA=GPIO5, SCL=GPIO6)
└── I2C Bus @ 400kHz
    └── TCA9548A Multiplexer (0x70)
        ├── Ch0: DRV2605 - Thumb (v3 only, MAX_ACTUATORS == 5) / Pinky (v2)
        ├── Ch1: DRV2605 - Pinky (v3) / Ring (v2)
        ├── Ch2: DRV2605 - Ring (v3) / Middle (v2)
        ├── Ch3: DRV2605 - Middle (v3) / Index (v2)
        └── Ch4: DRV2605 - Index finger (v3 only)
```

Both PCBs route the channels in reverse finger order: finger N is channel
`MAX_ACTUATORS - 1 - N` (v2: 3 - N, v3: 4 - N). Code works in fingers:
`selectChannel()` maps finger N to `FINGER_CHANNEL(N)` (`board_config.h`),
never open a raw channel number.

## I2C Multiplexer Rules

1. **Always close channels** after operations to prevent bus conflicts
2. **Select channel** before each DRV2605 operation
3. Motors share address 0x5A, differentiated by mux channel

```cpp
Result activate(uint8_t finger, uint8_t amplitude) {
    if (!selectChannel(finger)) return Result::ERROR_HARDWARE;
    _drv[finger].setRealtimeValue(amplitudeToRTP(amplitude));
    closeChannels();  // CRITICAL: Always close
    return Result::OK;
}
```

## Adaptive I2C Timing

Different I2C paths need different settling times:
- Standard channels: 5ms initialization delay
- Channel 4 (longer PCB trace): 10ms initialization delay

## v3 Power / Assembly Facts

- DRV2605s are powered **directly from VBat**. The WS2812 LED runs from a VBat
  rail switched by GPIO1, so it stays dark while GPIO1 is LOW.
  Motors need a battery: on USB alone, any LRA drive browns the drivers out
  to POR defaults (standby, silent) while I2C keeps working.
- GPIO1 = shared DRV2605 EN + TCA9548A reset + LED rail switch. LOW→HIGH **wipes all DRV2605
  registers** — re-run haptic configuration after any toggle.
- Motor JST silk labels 1–5 are in finger order: finger N ↔ port `N+1`
  (`MOTOR_SILK_PORT()` in `board_config.h`), on mux channel `4−N`.
- QA over serial: `MOTOR_DIAG` (buzz all channels + brownout canary),
  `MOTOR_TEST:<n>` (one finger, 2 s), `MOTOR_PRESENT` (per-port open-load
  probe). DRV2605 built-in diagnostics (MODE=6) are NOT valid for our LRAs —
  verified: attached LRAs fail identically to open ports. LRA
  auto-calibration (MODE=7) is not valid either: it fails working motors at
  rates that differ per motor (0 to 100% on the bench). `MOTOR_PRESENT`
  instead buzzes each port ~0.15s in the run config and looks for a dip in
  the chip's VBAT reading (`isMotorSupplyDip()` in `motor_check.h`).
  Needs battery power.

## Retry Logic

I2C operations can fail transiently. Use retry with backoff:
- 3 retry attempts
- Brief delay between retries
- Return failure only after all attempts exhausted
