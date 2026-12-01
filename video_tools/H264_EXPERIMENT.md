# H.264 playback experiment

The existing `.idx` + `.mjpg` player remains intact. The H.264 option handles a raw `.h264` file plus a same-name `.mp3` companion. Selecting an H.264 file saves the current place and restarts into a small dedicated playback loop, similar to game mode; Back returns to the normal player. The dedicated loop starts the matching MP3, uses its clock and duration, and seeks by restarting at the nearest indexed IDR keyframe. Encoder turns seek by 10 seconds, touch on the bottom progress line jumps to that part of the duration, and the controller has 10/30 second seek buttons.

## One-time setup

Install the Arduino library [`codec-h264-ESP32S3`](https://github.com/pschatzmann/codec-h264-ESP32S3), which wraps Espressif's software H.264 decoder, then compile for the ESP32-S3 with PSRAM enabled. `VIDEO_H264_EXPERIMENT` is already set to `1` near the top of `mp3_player.ino`.

The library is not installed in this workspace, and network access prevented fetching it here. With the option left at `0`, the current MJPEG firmware path does not include or depend on this library.

## Convert a sample

From a terminal:

```bash
cd "/home/satsuki/Documents/Arduino IDE Code/mp3_player"
chmod +x video_tools/convert_for_esp_h264.sh
video_tools/convert_for_esp_h264.sh "/path/to/sample.mp4" 10 30 160 320 192 "/path/to/sample_s3_10fps"
```

Arguments are input, fps, H.264 CRF, companion MP3 kbps, width, height, and optional output basename. Lower CRF gives better image quality and a larger file. Use 320×192 at 10 fps for the sharper version, or try 160×96 at 24 fps for smoother motion; the player doubles the smaller image to fill the screen. It reads the actual rate from the frame count and MP3 duration. Copy the generated `.h264` and `.mp3` together onto the SD card.

Encoder 1 pauses/resumes; turning it seeks by 10 seconds. Touching the bottom progress line seeks by duration, and the controller provides 10/30 second seek buttons. Back exits playback. The H.264 file is encoded as constrained-baseline H.264, with one-second IDR spacing and no B-frames.

## Restore the old video files

Copies of the pre-experiment MJPEG files are in `../mp3_player_mjpeg_backup/`. Set `VIDEO_H264_EXPERIMENT` back to `0` to disable the experimental decoder while keeping the MJPEG player available.
