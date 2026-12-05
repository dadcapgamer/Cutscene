# Hardware test checklist: Cutscene

Run through this on a real console before each release and note the model and firmware. Testers:
anything you can tick off, or anything that fails, is a useful report.

Console: ______ (PCH-1000 / PCH-2000 / PS TV)   Firmware: ______   Build: 0.9.2

The generated test set (`tools/make_test_videos.sh`, copied to `ux0:data/video/`) covers most of this.

- [ ] Installs from VitaShell; the first-run chooser appears; `ux0:data/video` is created, and videos copied there are found.
- [ ] 960×544 and 720p videos play smoothly with sound in sync.
- [ ] 4:3, portrait and odd-width videos show at the right shape in each picture size.
- [ ] A video with no audio plays.
- [ ] Thumbnails appear: sidecar images, embedded art, and frame grabs.
- [ ] Seeking by dragging, by D-pad and by double-tap lands where it should (check the frame-counter videos).
- [ ] Brightness and volume gestures work; tapping shows and hides the controls.
- [ ] Resume and "Start over" work; Up next starts the next video in the folder.
- [ ] A 30-minute file plays through without drifting or stopping.
- [ ] Leaving with the PS button mid-video and coming back doesn't hang.
- [ ] Closing Cutscene leaves other apps able to open.

If a video won't play, list it in `ux0:data/Cutscene/selftest.txt`, relaunch, and keep
`ux0:data/Cutscene/cutscene.log` for the issue.
