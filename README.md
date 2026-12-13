# My First Encyclopedia for Switch 2

<img src="switch2/icon.png" width="128" alt="icon: a tree house in a tree">

My First Encyclopedia (Knowledge Adventure, 1996; German edition: LexiKIDS Kinderlexikon) running on the
Nintendo Switch 2 as homebrew.

A built-in interpreter runs the original Windows 3.1 program from your disc. A platform layer stands in for Windows,
DOS, sound and MIDI music, and reads the files straight out of the disc image: no Windows, no DOSBox.

**Status:** complete and playable: tree house, presenters, movies, music, art room and Paint. English and German
discs tested; the language follows the disc.

You need your own disc. This project contains no game files.

## Setup

### What you need

- A Switch 2 that can run homebrew (hbmenu through kaiHEN).
- About 600 MB free on the SD card.
- An image of your disc: `.iso`, or `.cue` + `.bin` (`.img` works too). Don't have the disc any more? Images of the
  original CD are preserved on archive.org.
- `myfirstencyclopedia.nro` from a [release](../../releases), or one you built (see below).

### Install

1. On the SD card, make the folder `switch/myfirstencyclopedia/`.
2. Copy `myfirstencyclopedia.nro` and your disc image into it.
3. You should end up with:

   ```
   sdmc:/switch/myfirstencyclopedia/myfirstencyclopedia.nro
   sdmc:/switch/myfirstencyclopedia/My First Encyclopedia.iso
   ```

Keep one disc image per folder. The image is only read, never changed.

### Run

Start hbmenu through kaiHEN with title takeover (hold R while starting a game), then pick **My First Encyclopedia**.
Quitting ends the app completely and returns to the HOME menu, so nothing stays open between launches.

| Input | Action |
| --- | --- |
| Touch screen | click where you touch |
| Left stick | move the mouse pointer |
| A / ZR | left mouse button |
| B / ZL | right mouse button |
| X | Esc (skip intro or movie) |
| Y | F2 (music on/off) |
| − | on-screen keyboard (for typing, e.g. in Paint) |
| + | quit |

Pictures saved in Paint are in `sdmc:/switch/myfirstencyclopedia/BILDER/`. To update, replace only
`myfirstencyclopedia.nro`; your pictures stay.

If something goes wrong, `sdmc:/switch/myfirstencyclopedia/myfirstencyclopedia.log` has the log of the last run.

If you have questions or find a bug, please open an issue.

## Building from source

Needs Linux with Docker.

```bash
docker build -t lk-switch2 -f docker/switch2.Dockerfile docker     # once: the Switch toolchain
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD":/work/port -w /work/port/switch2 lk-switch2 \
  bash -c 'export DEVKITPRO=/opt/devkitpro; make -j8'               # build the NRO
```

The result is `out/switch2/myfirstencyclopedia.nro`. GitHub Actions builds it on every push. `Makefile.interp`
builds a headless Linux version for testing (`docker/tools.Dockerfile`, `tools/run_linux.sh`).

## Credits

- Made by Stef-ZT with [Claude Code](https://claude.com/claude-code) (Anthropic).
- [ounce-devkit](https://pkg.ouncebrew.org): kaiHEN, libounce and OunceVK, on top of devkitPro.
- DejaVu fonts for the text. Full list in [THIRD_PARTY.md](THIRD_PARTY.md).

My First Encyclopedia and LexiKIDS belong to their owners: Knowledge Adventure developed and published them. This
project is not affiliated with or endorsed by them.

## License

[MIT](LICENSE), for this project's own code only. It grants nothing in the original program or its files.
