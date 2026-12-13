# TV & bed voice controller (ESP32 + SEN0539)

ESP-IDF (v5.3+, tested build with v5.5.1) implementation of `state-machine.txt`
for the wiring in `circuit-scheme.txt`.

```
idf.py set-target esp32
idf.py build flash monitor
```

**All tunables are in [main/app_config.h](main/app_config.h)**: timeouts, number
limits, volume-step / channel-digit delays, IR timing, solenoid options,
button timing, SEN0539 command IDs and prompt file names.

## Files

| File | Purpose |
|---|---|
| `voice_sm.c` | the state machine (ASLEEP / LISTENING_COMMAND / ENTERING_NUMBER / AWAITING_CONFIRMATION / PROGRAMMING_IR) |
| `sen0539.c` | DF2301Q I2C driver (CMDID polling, wake time, mute, forced sleep) |
| `ir.c` | RMT IR learning (NEC, Samsung32, otherwise raw timings), NVS storage, 38 kHz transmit |
| `tv_actions.c` | background IR sequences (volume steps, channel digits), abortable |
| `bed.c` | 4 solenoid channels, timed auto-off, up/down interlock with dead time |
| `audio.c` | WAV prompts from SD card to MAX98357A |
| `button.c` | GPIO17 button |

## SEN0539 setup

Teach the module these command words **in this order** (learned IDs 5..17),
or change `SEN_ID_*` in `app_config.h` to match your order:

5 Confirm · 6 Cancel · 7 Bed up · 8 Bed down · 9 Back up · 10 Back down ·
11 Turn on TV · 12 Channel up · 13 Channel down · 14 Change channel to ·
15 Increase volume by · 16 Decrease volume by · 17 Remote programming

Digits use the built-in digit commands "zero".."nine" (IDs 52..61, set by `SEN_ID_DIGIT_ZERO`).

## SD card prompts

FAT32 card, 16-bit PCM WAV (mono or stereo, any sample rate), in the root:

`executing.wav, enter_number.wav, do_you_confirm.wav, canceled.wav,
programming_tv.wav, programming_done.wav, not_programmed.wav,
press_power.wav, press_channel_up.wav, press_channel_down.wav,
press_0.wav … press_9.wav, press_volume_up.wav, press_volume_down.wav`

A missing file is logged and skipped; the logic keeps working.

## Button (GPIO17)

* any press: stops solenoids and IR sequences at once
* short press: also cancels the active dialog ("Canceled", sleep); during the
  self-test it aborts the test
* hold 3 s: **self-test** (below). Remote programming is started by voice
  ("Remote programming").

## Self-test (hold the button 3 s)

1. Speaker: three-note chime of pure sine tones (clean sound = amplifier and
   speaker OK).
2. SD card (re-mounts it if needed) + every prompt file.
3. Voice module: I2C register read.
4. Infrared loopback: the LED sends 3 test frames (a pattern no TV reacts
   to) that the receiver must capture with the right pulse count and timing
   (within +/-250 us); on failure the console says which side to check.
5. Stored remote codes (table in the console).
6. Solenoid outputs: four short clicks in the order bed up, bed down, back up,
   back down (`SELFTEST_PULSE_SOLENOIDS 0` disables this - the bed may twitch).

Each test is announced on the speaker and in the console, followed by an
OK / warning / failed sound, and a summary table is printed at the end.
Announcement files on the SD card (tones are played if missing):
`test_sd_card.wav, test_voice_module.wav, test_infrared.wav, test_ir_codes.wav,
test_bed_outputs.wav, test_ok.wav, test_warning.wav, test_failed.wav,
test_all_passed.wav, test_some_failed.wav`

## Console diagnostics

At boot every peripheral is initialised and a **PERIPHERAL CHECK** summary is
printed (voice module, SD card + each prompt file, amplifier test beep, IR
LED -> receiver loopback test, stored IR codes, button). While
running:

* every recognised word ends with one `COMMAND` line listing the word, the
  state it arrived in and everything it caused, e.g.
  `COMMAND: "Confirm" (id 5) in AWAITING_CONFIRMATION => play executing.wav;
  bed up output ON for 12 s; state AWAITING_CONFIRMATION -> LISTENING_COMMAND`
* every state change and timeout is logged with the current
  context (command, digits so far, time left);
* remote programming logs each step `[n/15]`, a reminder every 3 s, every
  received frame (accepted / rejected and why), the decoded code and the NVS
  save, and a table of all stored codes at the end;
* the voice module's I2C link is monitored (`CONNECTION LOST` / `RESTORED`),
  the SD card is checked before each prompt;
* a one-line `STATUS` is printed every `STATUS_LOG_INTERVAL_MS`.

The MAX98357A and the solenoid MOSFETs are output-only and cannot be
detected electrically: use the boot beep / self-test chime and listen for the
solenoid clicks. The IR LED is verified through the receiver (loopback).
