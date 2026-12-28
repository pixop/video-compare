#!/bin/sh
set -eu

if [ "$#" -lt 1 ] || [ "$#" -gt 2 ]; then
  echo "usage: $0 OUT_DIR [--stress|--metrics|--vmaf]" >&2
  exit 1
fi

if ! command -v ffmpeg >/dev/null 2>&1; then
  echo "error: ffmpeg CLI is required to generate integration fixtures" >&2
  exit 1
fi

out_dir=$1
mkdir -p "$out_dir"

# MPEG-4 with GOP size 1 keeps every frame intra-coded so later seek
# scenarios can reuse the same generator without closed-GOP surprises.
# Separate output paths avoid VideoCompare single-decoder mode.
generate_clip() {
  dest=$1
  duration=$2
  rate=${3:-25}
  size=${4:-320x180}
  ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "testsrc=size=${size}:rate=${rate}:duration=${duration}" \
    -pix_fmt yuv420p -c:v mpeg4 -q:v 5 -g 1 \
    "$dest"
}

# FFmpeg 9 can drop stream-only HDR tags. Also mark the input frames
# to the FFV1 encoder in the VMAF and metric fixtures.
if [ "${2:-}" = "--vmaf" ]; then
  # Matched HLG and PQ grays at 1000 nits. The test side has a darker
  # third level and a growing strip of shifted edges on the left.
  rate=30
  scale=1920:1080
  shift='lt(X,1+N*3)'
  if [ -n "${PIXVQA_TEST_VMAF_UHD:-}" ]; then
    # A wider strip keeps the HFR trace below the model's upper clip.
    rate=60
    scale=3840:2160
    shift='2*lt(X,33+N*5)'
  fi
  vmaf_clip() {
    band="mod(X+2*Y+N*7+floor(X*Y/41)+$4,16)"
    value="if(lt($band,4),$5,if(lt($band,8),$6,if(lt($band,12),$2,$7)))"
    ffmpeg -hide_banner -loglevel error -y \
      -f lavfi -i "nullsrc=s=320x180:r=$rate:d=1,format=gbrp16le,geq=r='$value':g='$value':b='$value',scale=$scale:flags=neighbor:in_range=pc:out_range=pc" \
      -vf "setparams=color_primaries=bt2020:color_trc=$3" \
      -frames:v 6 -pix_fmt gbrp16le -color_range pc -colorspace rgb -color_primaries bt2020 -color_trc "$3" \
      -c:v ffv1 -level 3 -threads 4 "$out_dir/metrics_$1.mkv"
  }
  vmaf_clip ref_hlg 43690 arib-std-b67 0 13107 26214 56797
  vmaf_clip ref_pq 34699 smpte2084 0 16792 25683 43138
  vmaf_clip test_hlg 39321 arib-std-b67 "$shift" 13107 26214 56797
  vmaf_clip test_pq 32222 smpte2084 "$shift" 16792 25683 43138
  exit 0
fi

if [ "${2:-}" = "--metrics" ]; then
  # Lossless full-range BT.2020 sources. 49151 is the nearest RGB48 code
  # to 75% HLG, and 38060 is its 1000-nit rendering in PQ.
  generate_hdr_metrics_clip() {
    ffmpeg -hide_banner -loglevel error -y \
      -f lavfi -i "nullsrc=s=128x72:r=25:d=4,format=gbrp16le,geq=r=$2:g=$2:b=$2" \
      -vf "setparams=color_primaries=bt2020:color_trc=$3" \
      -pix_fmt gbrp16le -color_range pc -colorspace rgb -color_primaries bt2020 -color_trc "$3" \
      -c:v ffv1 -level 3 -threads 2 "$1"
  }

  generate_hdr_metrics_clip "$out_dir/metrics_hlg.mkv" 49151 arib-std-b67
  generate_hdr_metrics_clip "$out_dir/metrics_pq.mkv" 38060 smpte2084
  # At 30 fps and 0.25 s the six complete intervals have midpoints
  # 4,12,20,28,36,44. Every neighboring frame is deliberately black.
  sequence_clip() {
    ffmpeg -hide_banner -loglevel error -y \
      -f lavfi -i "nullsrc=s=128x72:r=30:d=2,format=gbrp16le,geq=r='$2':g='$2':b='$2'" \
      -vf "setparams=color_primaries=bt2020:color_trc=$3" \
      -frames:v 50 -pix_fmt gbrp16le -color_range pc -colorspace rgb -color_primaries bt2020 -color_trc "$3" \
      -c:v ffv1 -level 3 -threads 2 "$1"
  }
  sequence_clip "$out_dir/metrics_sequence_hlg.mkv" "if(eq(mod(N,16),4),49151,if(eq(mod(N,16),12),32768,0))" arib-std-b67
  sequence_clip "$out_dir/metrics_sequence_pq.mkv" 38060 smpte2084
  generate_clip "$out_dir/stress_left_25.mp4" 4
  generate_clip "$out_dir/stress_right_25.mp4" 4
  exit 0
fi

if [ "${2:-}" = "--stress" ]; then
  generate_clip "$out_dir/stress_left_25.mp4" 20
  generate_clip "$out_dir/stress_right_25.mp4" 20
  exit 0
fi

generate_clip "$out_dir/left_25.mp4" 1
# A 20 ms origin straddles the first rounding boundary at 30000/1001 fps.
ffmpeg -hide_banner -loglevel error -y -i "$out_dir/left_25.mp4" -c copy -output_ts_offset 0.020 "$out_dir/left_offset_25.mp4"
generate_clip "$out_dir/right_ntsc.mp4" 1 30000/1001
generate_clip "$out_dir/right0_25.mp4" 1
generate_clip "$out_dir/right1_25.mp4" 1
generate_clip "$out_dir/right2_25.mp4" 1
generate_clip "$out_dir/seek_left_25.mp4" 4
generate_clip "$out_dir/seek_right_25.mp4" 4

# Matroska loads its Cues lazily; exercise both sparse and all-keyframe FFV1 indexes.
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc=size=160x90:rate=25:duration=2" -c:v ffv1 "$out_dir/kf_ffv1_default.mkv"
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc=size=160x90:rate=25:duration=2" -c:v ffv1 -g 1 "$out_dir/kf_ffv1_gop1.mkv"

# MPEG-4 GOP 25 with 2 B-frames per GOP (identical left/right for integration).
generate_gop25_clip() {
  dest=$1
  duration=$2
  rate=${3:-25}
  size=${4:-320x180}
  ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "testsrc=size=${size}:rate=${rate}:duration=${duration}" \
    -pix_fmt yuv420p -c:v mpeg4 -q:v 5 -bf 2 -g 25 \
    "$dest"
}
generate_gop25_clip "$out_dir/seek_left_gop25.mp4" 4
generate_gop25_clip "$out_dir/seek_right_gop25.mp4" 4
generate_gop25_clip "$out_dir/kf_short_gop25.mp4" 2.5
# Matroska omits video stream duration here. The longer audio track makes
# the container duration extend past the last video frame.
ffmpeg -hide_banner -loglevel error -y -i "$out_dir/kf_short_gop25.mp4" \
  -f lavfi -i "anullsrc=r=48000:cl=mono:d=4" -map 0:v -map 1:a -c:v copy -c:a pcm_s16le \
  "$out_dir/kf_short_with_audio.mkv"

generate_gop_clip() {
  dest=$1
  duration=$2
  gop=${3:-50}
  rate=${4:-25}
  size=${5:-320x180}
  if ! ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "testsrc=size=${size}:rate=${rate}:duration=${duration}" \
    -pix_fmt yuv420p -c:v libx264 -preset ultrafast -g "${gop}" -keyint_min "${gop}" -bf 2 \
    "$dest"; then
    echo "warn: libx264 GOP fixture ${dest} not generated (encoder missing?)" >&2
  fi
}

generate_gop_clip "$out_dir/kf_left_gop50.mp4" 4 50
generate_gop_clip "$out_dir/kf_right_gop50.mp4" 4 50
generate_gop_clip "$out_dir/kf_asym_left_gop25.mp4" 4 25
generate_gop_clip "$out_dir/kf_asym_right_gop50.mp4" 4 50

# Nonzero video start time with B-frames and indexed keyframes, without requiring libx264.
ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i "testsrc=size=320x180:rate=50:duration=5" \
  -vf "setpts=PTS+0.02/TB" -pix_fmt yuv420p \
  -c:v mpeg4 -q:v 5 -g 50 -bf 2 \
  -video_track_timescale 16000 "$out_dir/kf_start_offset_left_50.mp4"
cp "$out_dir/kf_start_offset_left_50.mp4" "$out_dir/kf_start_offset_right_50.mp4"

# Union shift regression: left GOP 50 @ 48 fps (~1.041667 s keys, B-frames) + right keys only at 0 and 5.208333 s.
if ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i "testsrc=size=320x180:rate=48:duration=10" \
  -pix_fmt yuv420p -c:v libx264 -preset ultrafast -g 50 -keyint_min 50 -sc_threshold 0 -bf 2 \
  "$out_dir/kf_union_left_48.mp4"; then
  ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "testsrc=size=320x180:rate=48:duration=10" \
    -pix_fmt yuv420p -c:v libx264 -preset ultrafast -g 480 -keyint_min 480 -sc_threshold 0 -bf 2 \
    -force_key_frames "0,5.208333" \
    "$out_dir/kf_union_right_sparse_48.mp4" || true
fi
# Long-GOP, B-frame video with a delayed video origin. Each picture carries
# its frame number in eight binary stripes, independently of its timestamp.
# Remux each encoding into all three containers.
if ffmpeg -hide_banner -encoders 2>/dev/null | grep -q 'libx264 '; then
  set -- -c:v libx264 -preset ultrafast -bf 2 -sc_threshold 0
else
  set -- -c:v mpeg2video -q:v 3 -bf 2 -sc_threshold 1000000000 -flags +cgop
fi
# Independently encode the same marked pictures with different GOP lengths.
for variant in seek_marked seek_marked_alt; do
  gop=50
  if [ "$variant" = seek_marked_alt ]; then
    gop=75
  fi
  ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "nullsrc=s=128x96:r=25:d=10,geq=lum='if(bitand(N,pow(2,floor(X/16))),235,16)':cb=128:cr=128" \
    -f lavfi -i sine=frequency=880:sample_rate=48000:duration=10 \
    -map 0:v -map 1:a -vf "setpts=PTS+0.32/TB" "$@" -g "$gop" -c:a aac \
    -output_ts_offset 43200 -f mpegts "$out_dir/$variant.ts"
  for container in mp4 mkv; do
    ffmpeg -hide_banner -loglevel error -y -i "$out_dir/$variant.ts" \
      -map 0 -c copy "$out_dir/$variant.$container"
  done
done

# Also exercise independently encoded 10-bit HEVC/Matroska in software
# when the FFmpeg CLI provides a 10-bit x265 encoder.
if ffmpeg -hide_banner -h encoder=libx265 2>&1 | grep -q 'yuv420p10le'; then
  for variant in seek_hevc_marked seek_hevc_marked_alt; do
    gop=50
    if [ "$variant" = seek_hevc_marked_alt ]; then
      gop=75
    fi
    ffmpeg -hide_banner -loglevel error -y \
      -f lavfi -i "nullsrc=s=128x96:r=25:d=10,geq=lum='if(bitand(N,pow(2,floor(X/16))),235,16)':cb=128:cr=128" \
      -vf format=yuv420p10le -c:v libx265 -preset ultrafast -g "$gop" -bf 2 \
      -x265-params "log-level=error:pools=1:frame-threads=1:scenecut=0:open-gop=0" "$out_dir/$variant.mkv"
  done
fi

generate_clip "$out_dir/sync_left_25.mp4" 2 25
generate_clip "$out_dir/sync_right_30.mp4" 2 30
generate_clip "$out_dir/multi_sync_left_30.mp4" 3 30
ffmpeg -hide_banner -loglevel error -y -i "$out_dir/multi_sync_left_30.mp4" -c copy "$out_dir/multi_sync_30.mkv"
generate_clip "$out_dir/multi_sync_right0_25.mp4" 3 25
generate_clip "$out_dir/multi_sync_right1_25.mp4" 3 25
generate_clip "$out_dir/multi_sync_60.mp4" 3 60
generate_clip "$out_dir/multi_sync_24.mp4" 3 24
generate_clip "$out_dir/multi_sync_ntsc.mp4" 3 24000/1001
for rate in 24 ntsc 60; do
  ffmpeg -hide_banner -loglevel error -y -i "$out_dir/multi_sync_$rate.mp4" -c copy "$out_dir/multi_sync_$rate.mkv"
done
# Seek between keyframes so the initial alignment has to advance several pictures.
for rate in 24 30 120; do
  ffmpeg -hide_banner -loglevel error -y -f lavfi -i "testsrc2=size=160x90:rate=$rate:duration=3" -c:v mpeg4 -g 12 -bf 2 -q:v 5 "$out_dir/catchup_$rate.mp4"
  ffmpeg -hide_banner -loglevel error -y -i "$out_dir/catchup_$rate.mp4" -c copy "$out_dir/catchup_$rate.mkv"
done
ffmpeg -hide_banner -loglevel error -y -f lavfi -i "color=black:s=160x90:r=24:d=2" -c:v mpeg4 "$out_dir/black_24.mp4"
# Encode the picture number as eight vertical bars for SDL presentation checks.
for rate in 60 120; do
  ffmpeg -hide_banner -loglevel error -y -f lavfi \
    -i "nullsrc=s=160x90:r=$rate:d=2,geq=lum='if(bitand(N,pow(2,floor(X/20))),235,16)':cb=128:cr=128" \
    -c:v mpeg4 -q:v 3 "$out_dir/pictures_$rate.mp4"
done
generate_clip "$out_dir/crop_left_320.mp4" 1 25 320x180
generate_clip "$out_dir/crop_right0_640.mp4" 1 25 640x360
generate_clip "$out_dir/crop_right1_320.mp4" 1 25 320x180
generate_clip "$out_dir/crop_right2_160.mp4" 1 25 160x90
generate_clip "$out_dir/dynamic_left_43.mp4" 1 25 320x240
generate_clip "$out_dir/dynamic_right_169.mp4" 1 25 640x360
