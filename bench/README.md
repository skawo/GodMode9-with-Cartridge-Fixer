# Cartridge Fixer PC bench

Runs the real fixer sources (`arm9/source/utils/fixer*.c`, plus `game/romfs.c`, `game/exefs.c` and `common/utf.c`) on a PC against a fake console, with AddressSanitizer and UndefinedBehaviorSanitizer. Needs Linux or WSL, gcc with 32-bit support (`gcc-multilib` on Ubuntu) and Python 3.

```sh
bash bench/build.sh              # -> bench/out/fixbench
python3 -I bench/run_bench.py    # all scenarios; --only a,b to pick some, --keep to keep the SD folders
```

The build is 32-bit like the ARM9, and `host/include/types.h` makes `u32` an `unsigned long` as in devkitARM, so `-Wformat` checks the `%lu` formats the same way.

What the fake console does (`host/stubs.c`):

- The SD card is a host folder (`0:/` paths). The cartridge is the image file, read like GodMode9's driver: 0xBF commands of up to 0x800 sectors, a 0xC5 refresh before a command when `force_refresh` is set or every `refresh_call_every` commands.
- A virtual clock advances with every command (about 6 MB/s, 5 s per time-out), so checkpoints, flushes and the time estimate behave as on the console.
- Faults come from `fixersim.c`, the same code as the `FIXER_SIM` firmware, configured by `gm9/out/fixer_sim.cfg` in the SD folder.
- Buttons are scripted (`--keys`, `--abort-at`, `--abort-after`, `--hold-y`), `--stop-after` makes the cartridge stop answering, and every string drawn is checked against the screen width (font 6x10).
- Images are unencrypted (`make_image.py`); decryption and the hardware read path (`protocol_ctr.c`, `command_ctr.c`) are not exercised here.

`fixbench --help` is not implemented; the options are listed at the top of `host/main.c`.

Two longer checks: `fuzz_files.py` feeds damaged copies of every file the fixer reads and expects no crash; `sim_matrix.py` stops passes at random points, resumes them, and checks that they end as an uninterrupted pass.

On a console, `make FIXER_SIM=1 firm` builds `GodMode9_sim.firm`, which damages reads following `SD:/gm9/out/fixer_sim.cfg` (one `fault=<mode> <offset> <size> [p1] [p2]` line per range; the modes are listed at the top of `arm9/source/utils/fixersim.c`), to test the fixer with a healthy cartridge.
