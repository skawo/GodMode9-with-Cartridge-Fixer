# Changelog

## v2.2.1

From the logs of a night of retry passes with 2.2.0 on a worn cartridge.

Repair:
- Bit voting no longer slows every read. Counting a read's bits cost about as much as the read itself (0.7 ms per sector), and 2.2.0 counted them on every wrong read, even in blocks whose right data the rescue image already held: those went from 0.95 ms to 1.7 ms per sector read. Such blocks now count none, and the debug log no longer has its `vote check` lines.
- Voting stops on a sector whose wrong reads are not the right data with a few weak bits. On that cartridge a wrong read had about 1,000 wrong bits out of 4,096 and the majority was as wrong as one read, so every block that never read right tried about 175,000 vote candidates for nothing. From 64 reads on, a sector with more than 64 doubtful bits gets one last majority check, then its vote ends, and the debug log says `given up after N wrong reads`. Sectors with a few weak bits are voted on as before.
- A cartridge that stops answering is restarted. After hours of re-reads that cartridge stalled at 6:22 am and the run ended, about three hours before anyone looked. After 3 time-outs the fixer now cuts the slot's power and sets the cartridge up again, as taking it out and putting it back in does, then checks that it answers with the same ID and header. It tries 3 times, waiting longer each time, before the run ends as it did. `history.txt` counts the restarts that worked (`cart restarts N`).

Files for Luma:
- The copy is also offered after B or a stalled cartridge. It reads only the rescue image, which a stop leaves whole.

Fixes:
- The resume prompt cut the save date to the year ("saved 2026"): in the scan set `[0-9-: ]`, newlib reads `9-:` as a range and leaves the dash out.
- The settings screen counted the ranges of `bad.txt` instead of its blocks (38 instead of 42 when neighbouring blocks merged).

## v2.2.0

Repair:
- Bit voting. A sector the chip never gives right usually gets most of its bits right, with other bits wrong on each read. The fixer counts every bit over the wrong reads; at 16 reads, then at each doubling, it checks the majority, then flips its most doubtful bits both ways (up to 14 of them). With the reference each candidate sector must match its hash; without it the whole block must match its SHA-256. The report says `N rebuilt by vote` when this found the data.
- Faster with the reference. On a worn cartridge, blocks repaired against the reference cost about 2.2 ms per sector read in 2.1.0, against 1 ms once their right data was known. Sector checks now reuse the block's keystream instead of setting up the cipher each time, and the block's own hash is checked when a sector turns right (and every 64 rounds) instead of after every read that changed something. The retry and stuck limits are unchanged: blocks get as many reads as before.
- Retry passes also read the 16 level-3 blocks on each side of every listed block. Reading a block tens of thousands of times wears its neighbours: on one cartridge, 26 of the 28 blocks a full pass found newly bad were 1 to 16 blocks away from a block repaired before. `history.txt` counts them as `+N blocks around`.

Files for Luma (LayeredFS):
- `weak.map` in the cartridge folder remembers every level-3 block that read wrong at least once, across runs.
- After a run, the fixer can copy the game files over those blocks from the rescue image to `/luma/titles/<title id>/romfs`, where Luma reads them instead of the cartridge ("Enable game patching" must be on). It asks first: the weak-block files, the whole game, or nothing. Files are copied decrypted, and a copy stopped half-way is deleted. A weak-block file that never read right goes from its best read (marked `BEST READ`) once each of its blocks has been read, and is written again once it reads right; any other file goes only if verified. Files already on the SD card at their size are skipped, and B during the count skips the copy. Files an installed update also has are left out, and nothing is copied if an update is installed but cannot be read. `layeredfs.txt` lists what was copied and what was not. To undo, delete the folder.

Other:
- `rescue.map` is written only when it changed.
- The debug log compares each voted sector with its right data once known (wrong bits per read, wrong bits of the majority), to show whether voting suits a cartridge.
- Simulation builds: fault modes `garbage` (random data on every read) and `noisy Q` (12 weak bits per sector, each wrong with probability Q).

## v2.1.0

Built on skawo's v2.00. The fixer moved out of `gameutil.c` into `arm9/source/utils/fixer*.c`.

Repair:
- Sectors that change between two reads are re-read alone, and combinations of the values seen are tried against the block hash. A 1.5 MB `.code` with three unstable sectors needs about 40 % of the cartridge commands it used to.
- Once the right data of a block is known, only its wrong sectors are re-read. A repaired block must then read right in `Confirm reads` plain reads (no refresh, as the game reads) to count as fixed; otherwise it ends as RESCUED, with its right data saved.
- Read errors (time-outs, transfers that end early) are retried instead of being taken for corrupted data. In v2.00 the stale buffer could turn a healthy block into "unfixable". Three time-outs in one block end the pass, with its progress saved.
- The RomFS hash tables (levels 1 and 2) are repaired like other blocks. Blocks under a table block that stays bad are reported UNVERIFIABLE instead of unfixable.
- A bad header only affects its own partition.
- Healthy blocks are read 256 KB at a time and saved to the rescue image in large writes.

Passes:
- Modes: full pass, retry bad blocks (only what `bad.txt` lists), scan only. Several passes in a row, or Until stable.
- Until stable raises the tries by itself: when a pass repairs fewer than 1 bad block in 20, the retry and stuck limits double, up to 10000 and 1000. It stops after 5 passes in a row at those limits that repair nothing, or after 50 passes.
- A stopped pass (B, flat battery, power cut) can be resumed.
- Rescue image: every verified block is saved to `rescue.3ds`. Later passes use it as the right data.
- When done: blink the LED (red or green) or power off.

Reference mode (optional):
- A `.crh` file made from a `.3ds`, `.cci`, `.cia` or `.crh` of the same game, or from a healthy cartridge, gives the hash of every sector. It uses the `CRH1` layout of the noctis fork.
- Sectors read right are kept from one pass to the next, a block whose wrong sectors never change is given up sooner, and re-reading 2 sectors of 8 counts as a quarter of a try.
- Blocks under a dead hash table block are checked against the reference, and the table block is rebuilt in the rescue image.
- A block counts as fixed only once its own hash matches.

Screens and files:
- One folder per cartridge in `gm9/out/fixer/`: report, `history.txt`, `bad.txt`, rescue image.
- Plainer screens: progress bar, large percentage, time left, counts in words, and one box per sector of the block being repaired. The screens are redrawn a few times per second instead of on every read.
- Settings on three pages, saved in `gm9/out/fixer.cfg`. A changes the selected setting and a START button begins; the top screen says what the run will do.
- The time left no longer swells while a bad block is being repaired: it counts that block's own tries left apart from the pace of the pass, and small changes are smoothed.
- The fixer screens and prompts follow GodMode9's language, with a French translation. Reports, `history.txt` and `bad.txt` stay in English.
- The final screen sums up all the passes in a few lines. `history.txt` gives each pass its retry limit and its own refresh count.

Testing: more fault modes in `FIXER_SIM` builds.
