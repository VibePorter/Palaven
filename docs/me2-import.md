# 🧬 Importing a Mass Effect 2 Shepard

ME3's own *New Game → Import ME2 Character* works with saves from the PC or the Xbox 360 version of ME2, with no
desktop step.

## How to use it

1. Put the saves of one career in `sdmc:/switch/me3-nx/ME2/` (another folder: `me3_me2_import_dir`):
   PC saves (`.pcsav`) or Xbox 360 saves (`.xbsav`).
2. Start the game and choose *New Game → Import ME2 Character*. The career is listed next to any others.

At start the port converts the newest save (every save with `me3_me2_import_all = true`) from the PC byte order to
the Xbox 360's and stores it as a saved game of ME2 (title `454108CE`), where ME3's import looks for it. Xbox saves
are stored as they are.

- An existing staged career is never replaced: delete its folder to stage it again.
- ME3's own careers are never touched.
- Turn the whole feature off with `me3_me2_import = false`.

## Names

ME3 reads the first name of an imported save with its bytes swapped; the port corrects it
(`me3_me2_import_swap_name`). `me3_me2_import_name` is the name in the staged career's folder and title (default
`Shepard`). `me3_me2_import_latin_names` (`auto`: only when the game is not in Russian) writes a Cyrillic first name
in Latin letters (PC saves only).

The same conversion for the desktop is in `tools/me3/me2_import`. Code: `app/me3_src/me3_me2_import.cpp`,
`me3_me2_save.cpp`.
