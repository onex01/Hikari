#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
mkdir -p build/hub-deps build/hub
dependency=build/hub-deps/ffmpeg-kit-https-gpl.aar
sha=a14664a98b788219bde2219903f762538bdf68a3df0667b4f3ce6ffc9d89ece5
if [ ! -f "$dependency" ]; then
    curl -fL -o "$dependency.tmp" 'https://github.com/ffmpegkit-maintained/ffmpeg/releases/download/v7.1.7-lts-android/ffmpeg-kit-https-gpl-7.1.7-arm64-v8a-x86_64.aar'
    echo "$sha  $dependency.tmp" | sha256sum -c -
    mv "$dependency.tmp" "$dependency"
fi
echo "$sha  $dependency" | sha256sum -c -
"${GRADLE:-gradle}" -p tools/hub-android --no-daemon assembleDebug "$@"
cp tools/hub-android/build/outputs/apk/debug/hikari-home-hub-debug.apk "build/hub/Hikari-Hub-$(cat VERSION)-android.apk"
