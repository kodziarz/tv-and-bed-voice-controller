# TV & bed voice controller (ESP32 + SEN0539)

ESP-IDF (v5.3+, tested build with v5.5.1) implementation of `state-machine.txt`
for the wiring in [docs/circuit-scheme-B.txt](docs/circuit-scheme-B.txt).

This is the `hw-b-dfplayer` branch: prompts are played by a **DFPlayer Mini**.
The `main` branch is for the SD card reader + MAX98357A hardware. The two
firmwares and their SD cards are not interchangeable.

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
| `audio.c` | DFPlayer Mini driver (UART commands, BUSY pin, error reports) |
| `tools/make_sd_card.py` | converts the recordings into the files for the DFPlayer's SD card |
| `button.c` | GPIO17 button |

## SEN0539 setup

Teach the module these command words **in this order** (learned IDs 5..20),
or change `SEN_ID_*` in `app_config.h` to match your order:

5 Confirm · 6 Cancel · 7 Bed up · 8 Bed down · 9 Back up · 10 Back down ·
11 Turn on TV · 12 Channel up · 13 Channel down · 14 Change channel to ·
15 Increase volume by · 16 Decrease volume by · 17 Remote programming ·
18 Save logs · 19 Help! · 20 Set module volume

**"Help!"** stops everything at once in any state: all four solenoid outputs
off, IR sequences and remote programming aborted, dialog cancelled; then it
says "all stopped" and listens for the next command. Like every command it is
only heard while the module is awake (after the wake word).

**"Set module volume" <number>** sets the volume of the voice module and of
the DFPlayer prompts in % (10..100, 0 cancels), after "Confirm" like the other
number commands; "Executing" is already played at the new volume. The value
is kept in NVS and used again after a restart.

Digits use the built-in digit commands "zero".."nine" (IDs 52..61, set by `SEN_ID_DIGIT_ZERO`).

## DFPlayer SD card

The player finds prompts by number (`/mp3/0001.mp3` ...). Create the files from
the recordings (`executing.wav`, `press_0.wav`, ...) with ffmpeg installed:

```
python3 tools/make_sd_card.py ../nagrania/sdcard_audio sdcard
```

Copy the folder `sdcard/mp3` to the root of a FAT32 card (max. 32 GB) and put
it into the DFPlayer. The script takes the numbers and names from the
`PROMPT_*` list in `app_config.h`, so it stays in step with the firmware.
Self-test announcements without a recording become tones; to have them spoken,
add recordings with the names shown in the script's output and run it again.

`make_sd_card.py --sounds-only sdcard` creates only the beep (`0041.mp3`) and
the chime (`0042.mp3`).

The player's UART messages decide when a prompt has ended; the BUSY wire is
the fallback when the player's TX wire is missing.

A prompt that cannot be played is logged and skipped; the logic keeps working.
Set the volume with `AUDIO_VOLUME_PERCENT`.

## Button (GPIO17)

* any press: stops solenoids and IR sequences at once
* short press: also cancels the active dialog ("Canceled", sleep); during the
  self-test it aborts the test
* hold 3 s: **self-test** (below). Remote programming is started by voice
  ("Remote programming").

## Self-test (hold the button 3 s)

1. Speaker: three-note chime (clean sound = DFPlayer and speaker OK).
2. DFPlayer: UART answer, number of files, then every prompt is started
   silently to find missing files (about 0.7 s each); after every 10 files
   `0043_test_progress` is played so you know the test is still running
   (`SELFTEST_PROGRESS_EVERY`).
3. Voice module: I2C register read.
4. Infrared loopback: the LED sends 3 test frames (a pattern no TV reacts
   to) that the receiver must capture with the right pulse count and timing
   (within +/-250 us); on failure the console says which side to check.
5. Stored remote codes (table in the console).
6. Solenoid outputs: four short clicks in the order bed up, bed down, back up,
   back down (`SELFTEST_PULSE_SOLENOIDS 0` disables this - the bed may twitch).

Each test is announced on the speaker and in the console, followed by an
OK / warning / failed sound, and a summary table is printed at the end. If the
voice module, the infrared or the button is unusable, its own failure message
(below) is played instead of the general "failed".

## Peripheral failure messages

These failures are announced without a self-test, at boot and while running:

| Message | Played when |
|---|---|
| `0051_fail_voice_module` | the SEN0539 does not answer on I2C, or its register reads do not work |
| `0052_fail_infrared` | no test frame from the LED reaches the receiver (two tries at boot), or the ESP32 cannot send a code |
| `0053_fail_button` | the button reads pressed for `BUTTON_STUCK_MS` (15 s) without a break |

A message waits until no dialog is in progress, and is played once per failure,
at most every 10 minutes for the same peripheral (settings: `app_config.h`,
section 11). `PERIPHERAL FAILURE` and `failure ended` are logged.

Not announced: a failed DFPlayer, SD card or speaker (nothing left to speak
with - see the console), and the MOSFETs / solenoids (not detectable). The
infrared path is only tested at boot and in the self-test, so an LED that
breaks later is noticed at the next of these.

## Saving logs ("Save logs")

The latest 200 console lines are kept in RAM. Wake the module and say
**"Save logs"** (14th learned command, `SEN_ID_SAVE_LOGS 18`): it answers
"saving logs" at once, keeps collecting for 5 more seconds, writes everything
to the `logs` flash partition and then says "logs saved" (or "logs saving
error"). Settings: `app_config.h`, section 12.

Each save is one file ("batch") in the SPIFFS partition `logs` (1 MB):

```
/00012_20261215-140322.log      batch 12, saved 2026-12-15 14:03:22
/00013_boot00042-t000355.log    batch 13, clock not set: boot 42, 355 s after boot
```

The number grows with every batch, so any number of batches can share one
date; the oldest are deleted when there are 50 or the partition is 3/4 full.
A file is plain text: `#` header lines (batch, date, boot number, uptime of
the command, line counts), then the log lines; a `# ---- "save logs"
command ----` line marks where the command was heard.

The ESP32 has no battery-backed clock: until something sets the time
(`logstore_set_time()`, e.g. from a phone connected to the future WiFi
access point), batches are named by boot number and uptime.

The partition table changed: flash with `idf.py flash` (it writes the new
table; the stored IR codes in NVS stay).

## Web page (WiFi access point)

The ESP32 opens its own WiFi network `LozkoTV` (password in `app_config.h`,
section 13 - change it). Connect a phone or laptop and open
**http://192.168.4.1**:

* **Saved logs**: the batches saved with "Save logs", newest first; tap one
  to open it (with a download link).
* **Live log**: the console output, read from RAM once a second (nothing is
  written to flash for it).

Opening the page also sets the ESP32's clock from the phone, so batches
saved afterwards are named by date (until the next power-off).

`WEB_ENABLE 0` switches WiFi off. If the radio disturbs the audio or the
power supply, lower `WIFI_AP_MAX_TX_POWER_QDBM`.

## Console diagnostics

At boot every peripheral is initialised and a **PERIPHERAL CHECK** summary is
printed (voice module, DFPlayer + number of files, test beep, IR
LED -> receiver loopback test, stored IR codes, button). While
running:

* every recognised word ends with one `COMMAND` line listing the word, the
  state it arrived in and everything it caused, e.g.
  `COMMAND: "Confirm" (id 5) in AWAITING_CONFIRMATION => play 0001_executing;
  bed up output ON for 12 s; state AWAITING_CONFIRMATION -> LISTENING_COMMAND`
* every state change and timeout is logged with the current
  context (command, digits so far, time left);
* remote programming logs each step `[n/15]`, a reminder every 3 s, every
  received frame (accepted / rejected and why), the decoded code and the NVS
  save, and a table of all stored codes at the end;
* the voice module's I2C link is monitored (`CONNECTION LOST` / `RESTORED`),
  and the DFPlayer reports missing files and a removed card;
* a one-line `STATUS` is printed every `STATUS_LOG_INTERVAL_MS`.

The speaker and the solenoid MOSFETs cannot be detected electrically: use the
boot beep / self-test chime and listen for the solenoid clicks. The IR LED is verified through the receiver (loopback).
