#!/usr/bin/env bash
set -euo pipefail

usage() {
  echo "usage: $0 input_video [fps=10] [crf=30] [audio_kbps=160] [width=320] [height=192] [output_base]" >&2
}

[[ $# -ge 1 && $# -le 7 ]] || { usage; exit 2; }
input=$1
fps=${2:-10}
crf=${3:-30}
audio_kbps=${4:-160}
width=${5:-320}
height=${6:-192}
output_base=${7:-${input%.*}}

[[ -f "$input" ]] || { echo "input file not found: $input" >&2; exit 1; }
for tool in ffmpeg ffprobe; do
  command -v "$tool" >/dev/null || { echo "$tool is required" >&2; exit 1; }
done
[[ "$fps" =~ ^[0-9]+$ && "$fps" -ge 1 && "$fps" -le 27 ]] || { echo "fps must be 1..27" >&2; exit 2; }
[[ "$crf" =~ ^[0-9]+$ && "$crf" -ge 18 && "$crf" -le 40 ]] || { echo "CRF must be 18..40 (lower is better quality/larger files)" >&2; exit 2; }
[[ "$audio_kbps" =~ ^[0-9]+$ && "$audio_kbps" -ge 64 && "$audio_kbps" -le 320 ]] || { echo "audio_kbps must be 64..320" >&2; exit 2; }
[[ "$width" =~ ^[0-9]+$ && "$height" =~ ^[0-9]+$ && "$width" -ge 16 && "$height" -ge 16 ]] || { echo "width and height must be at least 16" >&2; exit 2; }
(( width % 2 == 0 && height % 2 == 0 )) || { echo "width and height must be even for yuv420p" >&2; exit 2; }

video_out="${output_base}.h264"
audio_out="${output_base}.mp3"
vf="fps=${fps},scale=${width}:${height}:force_original_aspect_ratio=decrease,pad=${width}:${height}:(ow-iw)/2:(oh-ih)/2:color=black,setsar=1,format=yuv420p"

echo "Encoding H.264 baseline ${width}x${height} at ${fps} fps (CRF ${crf})..."
ffmpeg -hide_banner -y -i "$input" -map 0:v:0 -an -vf "$vf" \
  -c:v libx264 -preset ultrafast -tune zerolatency -profile:v baseline -level:v 2.1 \
  -crf "$crf" -g "$fps" -keyint_min "$fps" -bf 0 -refs 1 \
  -x264-params "scenecut=0:repeat-headers=1:slices=1" -f h264 "$video_out"

audio_stream=$(ffprobe -v error -select_streams a:0 -show_entries stream=index -of csv=p=0 "$input")
if [[ -n "$audio_stream" ]]; then
  echo "Encoding companion MP3 at ${audio_kbps} kbps..."
  ffmpeg -hide_banner -y -i "$input" -map 0:a:0 -vn -c:a libmp3lame -b:a "${audio_kbps}k" -ar 44100 -ac 2 "$audio_out"
  echo "Created: $video_out and $audio_out"
else
  echo "Input has no audio; no companion MP3 was created."
  echo "Created: $video_out"
fi

echo "Copy the matching .h264 and .mp3 files together. H.264 playback supports seeking from its indexed IDR keyframes."
