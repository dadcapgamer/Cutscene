#!/bin/sh
# Generate a set of dummy test videos that exercise Cutscene's player and library.
#   tools/make_test_videos.sh [out_dir]        (default: Cutscene/test-videos)
# Then:  CUTSCENE_LIBRARY="$PWD/test-videos" ./build/cutscene
# Copy the folder's contents to ux0:video/ to test on the Vita (install over VitaShell, no plugins writing).
#
# Encoding matches what SceAvPlayer plays: H.264 Main, yuv420p, <= 1280x720, AAC-LC 48 kHz stereo,
# moov atom up front (+faststart).
set -e
command -v ffmpeg >/dev/null || { echo "needs ffmpeg (brew install ffmpeg)"; exit 1; }
here="$(cd "$(dirname "$0")/.." && pwd)"
out="${1:-$here/test-videos}"
mkdir -p "$out"
cd "$out"

V="-c:v libx264 -profile:v main -level 3.1 -pix_fmt yuv420p -preset veryfast -crf 30 -g 48"
A="-c:a aac -b:a 96k -ar 48000 -ac 2"
M="-movflags +faststart -y -loglevel error"

# mk <out> <seconds> <video source> [extra args...]   (1 kHz-ish tone, pitch varies per file)
tone=330
mk() {
    o="$1"; t="$2"; src="$3"; shift 3
    mkdir -p "$(dirname "$o")"
    echo "  $o"
    ffmpeg -f lavfi -i "$src" -f lavfi -i "sine=frequency=$tone:sample_rate=48000" \
        -t "$t" $V $A "$@" $M "$o"
    tone=$((tone + 55))
}

echo "Generating into $out"

# --- picture checks
mk "Colour Bars (2024).mp4"          30  "smptehdbars=size=960x544:rate=30"          # colours / NV21 upload
mk "Native 960x544 Counter.mp4"      120 "testsrc=size=960x544:rate=30"              # frame counter: seek accuracy
mk "HD 720p Counter (2024).mp4"      300 "testsrc=size=1280x720:rate=30"             # max decode size, 5 min seek bar
mk "Old TV 4x3.mp4"                  60  "testsrc2=size=640x480:rate=25"             # Fit / Fill / 4:3 modes
mk "Odd Width 854x480.mp4"           45  "testsrc2=size=854x480:rate=24"             # width not /16: padded frames
mk "Tiny 320x180.mp4"                30  "rgbtestsrc=size=320x180:rate=30"           # upscaling, Original mode
mk "Phone Vertical Clip.mp4"         20  "testsrc2=size=406x720:rate=30"             # portrait pillarbox
mk "Fractal Zoom (2023).mp4"         60  "mandelbrot=size=960x544:rate=30"           # busy motion / bitrate

# --- length / playback-state checks
mk "Short Clip 5s.mp4"               5   "testsrc2=size=960x544:rate=30"             # ends fast: Up next countdown
mk "Long Movie (2022).mp4"           1800 "testsrc2=size=640x360:rate=24" -crf 38    # 30 min: resume, 95% watched, ±60 s
echo "  Silent No Audio.mp4"
ffmpeg -f lavfi -i "testsrc=size=960x544:rate=30" -t 30 $V -an $M "Silent No Audio.mp4"   # no audio track

# --- naming / metadata / thumbnails
mk "Some.Dotted.Release.Name.2021.mp4" 20 "testsrc2=size=960x544:rate=30" -metadata title="Title From MP4 Tag"
mk "Dotted.Show.S02E05.mp4"          20  "testsrc2=size=960x544:rate=30"             # -> "Dotted Show S02E05"
mk "Extension Test.m4v"              15  "testsrc2=size=960x544:rate=30"             # .m4v is scanned too

mk "Sidecar Poster (2024).mp4"       20  "smptehdbars=size=960x544:rate=30"
ffmpeg -f lavfi -i "mandelbrot=size=400x600" -frames:v 1 $M "Sidecar Poster (2024).jpg"   # <name>.jpg thumbnail

ffmpeg -f lavfi -i "rgbtestsrc=size=600x900" -frames:v 1 $M cover_tmp.jpg
echo "  Embedded Cover (2024).mp4"                                                    # cover art inside the MP4
ffmpeg -f lavfi -i "testsrc2=size=960x544:rate=30" -f lavfi -i "sine=frequency=660:sample_rate=48000" -i cover_tmp.jpg \
    -t 20 -map 0:v -map 1:a -map 2:v \
    -c:v:0 libx264 -profile:v:0 main -level:v:0 3.1 -pix_fmt:v:0 yuv420p -preset veryfast -crf 30 -g 48 \
    $A -c:v:1 copy -disposition:v:1 attached_pic $M "Embedded Cover (2024).mp4"
rm -f cover_tmp.jpg

# --- a show in season folders: "Test Show S01E01", folder poster, Up next chaining
for e in 1 2 3; do
    mk "Test Show/Season 1/S01E0$e.mp4" 15 "testsrc=size=960x544:rate=30"
done
mk "Test Show/Season 2/S02E01.mp4"   15  "testsrc2=size=960x544:rate=30"
ffmpeg -f lavfi -i "smptehdbars=size=600x900" -frames:v 1 $M "Test Show/poster.jpg"

# --- deep nesting (scanner goes 6 levels)
mk "Nested/a/b/c/d/Deep Five Levels.mp4" 10 "testsrc2=size=960x544:rate=30"

find . -name '._*' -delete
echo "Done: $(find . -name '*.mp4' -o -name '*.m4v' | wc -l | tr -d ' ') videos, $(du -sh . | cut -f1)"
