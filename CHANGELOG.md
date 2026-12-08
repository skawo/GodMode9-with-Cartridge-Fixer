# Changelog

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
