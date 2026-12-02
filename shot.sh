#!/bin/sh
# Headless GPU screenshot of the desktop build for design review.
#   ./shot.sh out.png "r,r,ok" [VAR=value ...]   (tokens: u d l r L R ok back tri sq start select wait)
cd "$(dirname "$0")/build" || exit 1
out="$1"; script="$2"; shift 2
rm -rf shotdata && mkdir -p shotdata
case "$out" in /*) ;; *) out="$PWD/../$out" ;; esac
env CUTSCENE_DATA="$PWD/shotdata" ASTRO_ASSETS="$PWD/../../astro" ASTRO_SHOT=1 MC_SHOT="$out" MC_SCRIPT="$script" "$@" ./cutscene
