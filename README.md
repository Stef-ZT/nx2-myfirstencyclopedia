# My First Encyclopedia for Nintendo Switch 2

<img src="switch2/icon.png" width="128" alt="icon: a tree house in a tree">

An unofficial way to play the 1996 children's encyclopedia **My First Encyclopedia** (German edition:
**LexiKIDS Kinderlexikon**) by Knowledge Adventure on a Nintendo Switch 2 that runs homebrew (`.nro`).

**You need your own disc.** This project contains no part of the original program or its data. At start it reads
everything from an image of your disc: the tree house, the presenters, the movies, the art room and Paint.

## Install
1. Download `myfirstencyclopedia-nx2.zip` from the [Releases](../../releases) page.
2. Copy `switch/myfirstencyclopedia/myfirstencyclopedia.nro` to your SD card (any folder works).
3. Put an image of your disc into **the same folder**:
   - `.iso`, or
   - `.cue` + `.bin` (raw image, as made by most ripping tools), or `.img`.
4. Start it from the homebrew menu.

The language follows the disc: the English disc plays in English, the German disc in German.
With more than one image in the folder the first one is used (`.cue` before `.iso`, then alphabetical),
so keep one image per folder.

| Disc | Volume label | Tested |
|---|---|---|
| My First Encyclopedia (English) | `MYFIRST` | yes |
| LexiKIDS Kinderlexikon (German) | `LEXIKIDS` | yes |

Other editions (for example Hebrew) may work if they use the same program; untested.

Don't have the disc any more? Images of the original CD are preserved on archive.org.

Your disc image is only read, never changed. The app writes only into its own folder: `ka.ini` (settings),
`BILDER/` (pictures saved in Paint), `TEMP/` and `myfirstencyclopedia.log`.

## Controls
| Input | Action |
|---|---|
| Touch screen | click where you touch |
| Left stick | move the mouse pointer |
| A / ZR | left mouse button |
| B / ZL | right mouse button |
| X | Esc (skip intro or movie) |
| Y | F2 (music on/off) |
| − | on-screen keyboard (for typing, e.g. in Paint) |
| + | quit |

## How it works
The original program is a 32-bit Windows 3.1 program (Watcom Win386) plus a 16-bit Paint program. This project
contains an x86 interpreter for both and reimplements the parts of Windows, DOS and multimedia they use (windows,
graphics, sound, MIDI music with a small FM synthesizer, files). Instead of a CD drive it reads the ISO 9660 file
system straight out of the disc image. Details: `src/` (start with `lk_vfs.c`, `lk_cpu32.c`, `lk_win16.c`).

## Build
Needs Docker.
```sh
docker build -t lk-switch2 -f docker/switch2.Dockerfile docker
docker run --rm --user "$(id -u):$(id -g)" -v "$PWD":/work/port -w /work/port/switch2 lk-switch2 \
  bash -c 'export DEVKITPRO=/opt/devkitpro; make -j8'
# -> out/switch2/myfirstencyclopedia.nro
```
A headless Linux build for testing (screenshots and scripted input, no window):
```sh
docker build -t lk-tools -f docker/tools.Dockerfile docker
tools/cc.sh 'make -f Makefile.interp -j8'
# put a disc image into a folder, e.g. out/disc/, then:
BIN=out/linux-interp/lexikids LK_BASE=/work/port/out/disc SHOTS=shots tools/run_linux.sh 60000 "25000:click 320 175"
```
GitHub Actions builds the nro on every push (`.github/workflows/build.yml`, download under the run's artifacts).

## Credits
Made by **Stef-ZT** together with **Claude Code** (Anthropic's AI coding assistant), which wrote most of the code:
the x86 and Windows 3.1 emulation, the disc image reader and the Switch 2 port.

## Legal
Unofficial fan project, not affiliated with or endorsed by Knowledge Adventure or any current rights holder.
"My First Encyclopedia" and "LexiKIDS" are trademarks of their respective owners and are used here only to say
which disc this works with. Do not share disc images. The code in this repository is MIT licensed (`LICENSE`);
third-party parts are listed in `THIRD_PARTY.md`.
