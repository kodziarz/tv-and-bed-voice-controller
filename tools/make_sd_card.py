#!/usr/bin/env python3
"""Prepare the files for the DFPlayer Mini's SD card.

Usage: make_sd_card.py RECORDINGS_DIR OUTPUT_DIR
       make_sd_card.py --sounds-only OUTPUT_DIR      (just the beep and chime)

Reads the prompt list ("NNNN_name") from main/app_config.h, converts
RECORDINGS_DIR/name.wav (or .mp3) to OUTPUT_DIR/mp3/NNNN.mp3 and generates the
beep and the chime. Self-test announcements without a recording are replaced
by tones. Copy the resulting "mp3" folder to the root of a FAT32 card.
Needs ffmpeg.
"""
import pathlib
import re
import subprocess
import sys

# Notes as (frequency in Hz, duration in s); frequency 0 = pause. Every sound
# gets a silent lead-in because the player may swallow the start of a file.
LEAD_IN = [(0, 0.3)]
PING = [(660, 0.2)]
TONES = {
    "beep": [(1000, 0.3)],
    "chime": [(523, 0.35), (0, 0.08), (659, 0.35), (0, 0.08), (784, 0.7)],
    "test_audio_player": PING,
    "test_voice_module": PING,
    "test_infrared": PING,
    "test_ir_codes": PING,
    "test_bed_outputs": PING,
    "test_ok": [(880, 0.12), (0, 0.06), (1320, 0.16)],
    "test_warning": [(660, 0.15), (0, 0.08), (660, 0.15)],
    "test_failed": [(300, 0.6)],
    "test_all_passed": [(523, 0.15), (659, 0.15), (784, 0.15), (1047, 0.3)],
    "test_some_failed": [(440, 0.25), (0, 0.08), (300, 0.5)],
    "all_stopped": [(880, 0.1), (0, 0.05), (880, 0.1), (0, 0.05), (880, 0.1)],
    "saving_logs": [(660, 0.12)],
    "logs_saved": [(660, 0.12), (0, 0.06), (990, 0.2)],
    "logs_save_error": [(660, 0.12), (0, 0.06), (300, 0.5)],
    "test_progress": [(660, 0.08), (0, 0.06), (660, 0.08)],
    # one, two or three high beeps after a low tone
    "fail_voice_module": [(300, 0.5), (0, 0.15), (880, 0.15)],
    "fail_infrared": [(300, 0.5), (0, 0.15), (880, 0.15), (0, 0.12), (880, 0.15)],
    "fail_button": [(300, 0.5), (0, 0.15), (880, 0.15), (0, 0.12), (880, 0.15), (0, 0.12), (880, 0.15)],
}
TONE_LEVEL = 0.4  # peak, 1.0 = full scale
FADE = 0.015  # s, avoids clicks
ENCODE = ["-ac", "1", "-ar", "44100", "-codec:a", "libmp3lame", "-b:a", "128k",
          "-map_metadata", "-1", "-id3v2_version", "0", "-write_xing", "0"]


def ffmpeg(args, out):
    subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-y", *args, *ENCODE, str(out)],
                   check=True)


def tone(notes, out):
    notes = LEAD_IN + notes
    inputs, filters = [], []
    for i, (freq, length) in enumerate(notes):
        expr = f"{TONE_LEVEL}*sin(2*PI*{freq}*t)*min(1,min(t,{length}-t)/{FADE})"
        inputs += ["-f", "lavfi", "-i", f"aevalsrc='{expr}':s=44100:d={length}"]
        filters.append(f"[{i}:a]")
    graph = "".join(filters) + f"concat=n={len(notes)}:v=0:a=1[a]"
    ffmpeg([*inputs, "-filter_complex", graph, "-map", "[a]"], out)


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    sounds_only = sys.argv[1] == "--sounds-only"
    src, dst = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2]) / "mp3"
    config = pathlib.Path(__file__).resolve().parent.parent / "main" / "app_config.h"
    prompts = re.findall(r'"(\d{4})_(\w+)"', config.read_text(encoding="utf-8"))
    if len({n for n, _ in prompts}) != len(prompts):
        sys.exit("app_config.h uses a file number twice")
    if sounds_only:
        prompts = [p for p in prompts if p[1] in ("beep", "chime")]
    dst.mkdir(parents=True, exist_ok=True)

    missing = []
    for number, name in sorted(prompts):
        out = dst / f"{number}.mp3"
        recording = next((p for p in (src / f"{name}.wav", src / f"{name}.mp3") if p.is_file()), None)
        if recording:
            ffmpeg(["-i", str(recording)], out)
            print(f"{out.name}  {recording.name}")
        elif name in TONES:
            tone(TONES[name], out)
            print(f"{out.name}  {name}: generated tone")
        else:
            missing.append(name)
            print(f"{out.name}  {name}: NO RECORDING")
    print(f"\n{len(prompts) - len(missing)} of {len(prompts)} files written to {dst}")
    if missing:
        sys.exit("missing recordings: " + ", ".join(missing))


if __name__ == "__main__":
    main()
