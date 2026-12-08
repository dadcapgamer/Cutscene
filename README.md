# Cutscene

Cutscene is a video player for the PS Vita. Copy MP4 videos to the memory card and play them, with thumbnails, resume and Up next. Decoding runs on the Vita's hardware decoder.

> **Public beta (0.9.3).** Tested on one PS Vita 2000 (PCH-2000) on firmware 3.65 with HENkaku Ensō, where 960×544 and 720p videos play at 30 fps. It hasn't been tried yet on the original Vita (PCH-1000), on PS TV or on other firmware. If you try it there, please report back, even if everything works.

## Screenshots

| | |
|---|---|
| ![Library with Continue watching](docs/screenshots/library.png) | ![A show folder](docs/screenshots/show.png) |
| ![Player](docs/screenshots/player.png) | ![Settings: Library or Folders](docs/screenshots/settings.png) |

Desktop renders of the Vita interface at its native 960×544, with made-up test music, videos and games.

## Install

1. Download `Cutscene.vpk` from the release.
2. Copy it to your Vita and install it with VitaShell.
3. Put your videos in `ux0:data/video/`. Cutscene creates this folder the first time it runs. Folders inside it are fine (for example `Show/Season 1/`). You can pick a different folder in Settings → Library.

### Where to keep your videos

Use a folder you made yourself, not the Vita's own `ux0:video`.

`ux0:video` belongs to the system's Video app, the same way `ux0:music` belongs to the Music app. On some boots the Vita refuses its media folders to homebrew, with error `0x80010001`, even for apps like Cutscene that have full access to the memory card. This has been seen with `ux0:music`. Folders you create yourself haven't been blocked. That's why `ux0:data/video` is the default, but any folder of your own works, such as `ux0:Videos` or `ux0:Movies`. The Vita may not have a `ux0:video` folder at all until its Video app makes one.

If you used an earlier version of Cutscene, it keeps the folder you were using. The new default only applies to new installs.

**Supported videos:** MP4 or M4V with H.264 video and AAC audio, up to 1280×720. Bigger videos don't fit in the memory the decoder can use while Cutscene's interface is running. Other formats (MKV, AVI, HEVC) and 1080p need converting first, for example with HandBrake.

## Features

- **Two ways to browse**, chosen the first time you open Cutscene and changeable any time in Settings → Browsing (the two options sit side by side):
  - **Library**: a grid of thumbnails that follows your folders. The top level starts with a **Continue watching** row, then your folders and any loose videos. Open a folder (✕) to see what's inside, and ○ to go back up. A video only appears in its own folder, so a show's episodes stay together in `Show/Season 1/`. Folders show a poster (`poster.jpg` / `folder.jpg` / `cover.jpg` inside them, or the first episode's thumbnail) and how many videos are left to watch. Select switches between A–Z and newest first.
  - **Folders**: the memory card as it is, as a list of folders and files. Each file shows its length, the time left, or whether it's watched.
- **Thumbnails**, in order of preference:
  1. an image beside the video (`<name>.jpg/.png`, or `poster`/`folder`/`cover` `.jpg/.png` in the folder);
  2. the cover art inside the MP4;
  3. a frame from about 10% in, cached in `ux0:data/Cutscene/thumbs/`. Cutscene grabs these in the background while you browse, so they're ready by the time you scroll to them. Until a thumbnail is ready its tile is a plain placeholder, and the image fades in when it arrives.
- **Resume where you left off**, with a "Start over" offer (□). Videos count as watched past 95%.
- **Up next**: when a video ends, the next one in the same folder starts after an 8-second countdown.
- **Player**:
  - picture size (Fit / Fill / Stretch / 16:9 / 4:3 / Original);
  - a seek bar you can drag;
  - previous / next video;
  - a Playback options sheet;
  - brightness (a dim overlay) and volume.
- **Library index**: the library folder is scanned on a background thread, up to 6 levels deep and 3,000 files, and cached in `ux0:data/Cutscene/library.tsv`. Watch history is kept in `history.tsv`.
- **Titles** come from the MP4's title tag. Otherwise the file name is tidied: `Breaking.Bad.S01E01` becomes "Breaking Bad S01E01", and `Show/Season 1/S01E02.mp4` becomes "Show S01E02".
- **Themes and accent colours** in Settings → Appearance.

## Controls

| | Browse | Player |
|---|---|---|
| ✕ | play / resume | play / pause |
| □ | start over (in progress) | next video ("Start over" while the resume note shows) |
| △ | options (resume, from start, mark watched, go to folder) | playback options |
| ○ | up a folder | back |
| Select | sort: A–Z / newest first | |
| L / R | | skip back / forward (same amount) |
| D-pad | move | ← → skip (5/10/15/30 s), ↑ ↓ volume |
| Start | Settings | |

Touch:
- **Browsing**: tap a thumbnail to focus it, and tap it again to play. Long press opens its options. Shelves and grids scroll with momentum. Hints and the back affordance can be tapped too.
- **Player**: tap the picture to show or hide the controls. Double-tap the left or right third to skip; further taps add to the skip. Drag across the picture to seek. Drag up or down on the left half for brightness, or on the right half for volume.

## Reporting a problem

`TESTING.md` is the checklist used on hardware before each release. Ticking off parts of it on your console is a useful report too.

Open an issue with:
- your model (PCH-1000, PCH-2000 or PS TV) and firmware;
- what you did and what happened, and for playback problems the video's resolution and codec (MediaInfo shows these);
- the log, `ux0:data/Cutscene/cutscene.log` (VitaShell's FTP server is the quickest way to copy it).

If a video won't play, Cutscene can test it in several decoder setups. Put the video's full path (for example `ux0:data/video/clip.mp4`) on a line in `ux0:data/Cutscene/selftest.txt` and launch Cutscene. It plays each listed video for 15 seconds, writes the results to the log and renames the file `selftest.done`. Include that log.

**Not yet confirmed on hardware, so reports are especially welcome:** frame-grab thumbnails on large libraries; the touch gestures and double-tap timing; very long files.

## Build

Cutscene needs [Astro](https://github.com/dadcapgamer/astro) and [media-common](https://github.com/dadcapgamer/media-common) checked out beside it:

```bash
git clone https://github.com/dadcapgamer/Cutscene.git
git clone https://github.com/dadcapgamer/astro.git
git clone https://github.com/dadcapgamer/media-common.git
cd Cutscene
```

```bash
export VITASDK=$HOME/vitasdk PATH=$VITASDK/bin:$PATH
cmake -S . -B build-vita && cmake --build build-vita -j        # -> build-vita/Cutscene.vpk
```

The desktop build is for iterating on the interface and taking screenshots. Its player shows a moving test pattern on a fake clock.

```bash
cmake -S . -B build -DASTRO_DESKTOP=ON && cmake --build build -j
tools/make_test_videos.sh                              # 21 dummy videos in test-videos/ (needs ffmpeg)
CUTSCENE_LIBRARY="$PWD/test-videos" ./build/cutscene
./shot.sh design/shots/02_home.png "r" CUTSCENE_SCREEN=browse     # GPU screenshot with scripted input
```

The test videos cover colour bars, frame counters for checking seeks, 4:3, portrait, odd widths, 720p, a 30-minute file, a file with no audio, title tags, sidecar and embedded art, season folders and deep nesting. Copy the set to `ux0:data/video/` to test on a console. They're generated, so they aren't in git.

Shot variables:
- `CUTSCENE_SCREEN=first|browse|folders|settings` picks the starting screen.
- `CUTSCENE_DATA=<dir>` uses another data folder (put a `history.tsv` there to see Continue watching).
- `CUTSCENE_PLAY=<n>` plays the n-th newest video.
- `CUTSCENE_UPNEXT=1` jumps to the end, so the Up next card shows.

The version lives in one place: `APP_VERSION` in `CMakeLists.txt`.

### Decoder memory

SceAvPlayer's buffers must be physically contiguous: CDRAM, or else `USER_MAIN_PHYCONT_NC_RW`. Uncached RAM gives one frame and then the decoder stops (Vita3K doesn't show this). Graphics memory is taken by the renderer, so video comes out of the ~26 MB contiguous pool. Cutscene asks the decoder for 2 frame buffers: with 3, a 720p video uses 25.1 MB of that pool; with 2, about 23.7 MB, at the same 30 fps.

## Licence

MIT; see `LICENSE`. Third-party code and assets are listed in `THIRD_PARTY_NOTICES.md`.
