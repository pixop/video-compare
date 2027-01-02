#!/bin/sh
set -eu

app=$1
expect_error() {
    expected=$1
    shift
    if output=$("$app" --no-auto-options-file "$@" 2>&1); then
        echo "Unexpected success for $*" >&2
        exit 1
    fi
    case "$output" in
        *"Error: $expected"*) ;;
        *) echo "Expected '$expected' for $*, got '$output'" >&2; exit 1 ;;
    esac
}

# A conflicting tone map stops startup after all inputs have been parsed, before opening files.
expect_error 'Left: --hdr requires -T off' --hdr -T on --hdr-gain .5:2 --sdr-white-nits :203 --hlg-peak-nits 600: \
    __ 'right::hdr-gain=1.5::sdr-white-nits=80::hlg-peak-nits=400' __
expect_error 'Right: --hdr requires -T off' --hdr -T off:on --hdr-gain 1 --sdr-white-nits 1 --hlg-peak-nits 10000 left right

# Check the actual rejected tags before a file-open error can hide a typo.
expect_error 'Right: --hdr unknown transfer (transfer=bad, primaries=bt2020, matrix=bt2020nc)' --hdr -P :bt2020 -C :bt2020nc -N :bad left right
# Earlier libavutil releases match a valid color name at the start of a typo.
expect_error 'Right: --hdr unknown transfer (transfer=bt2020-100, primaries=auto, matrix=auto)' --hdr -N :bt2020-100 left right
expect_error 'Left: --hdr unknown primaries (transfer=linear, primaries=bt2020nc, matrix=auto)' --hdr -P bt2020nc: -N linear: left right
expect_error 'Right: --hdr unknown matrix (transfer=auto, primaries=auto, matrix=bt2020ncc)' --hdr left right::color-space=bt2020ncc
expect_error 'Right: --hdr unsupported BT.2020 constant-luminance matrix (transfer=bt2020-10, primaries=bt2020, matrix=bt2020c)' --hdr -N :bt2020-10 -P :bt2020 -C :bt2020c left right

for opt in hdr-gain sdr-white-nits hlg-peak-nits; do
    expect_error "--$opt requires --hdr" "--$opt" 1 left right
    expect_error "--$opt requires --hdr" left "right::$opt=1"
    expect_error "--$opt " --hdr "--$opt" : left right
    expect_error "--$opt " --hdr "--$opt" 1:0 left right
    expect_error "--$opt " --hdr left right "other::$opt="
    expect_error "--$opt " --hdr left right "other::$opt=1:2"
done
expect_error '--sdr-white-nits ' --hdr --sdr-white-nits 1.5: left right
expect_error '--hlg-peak-nits ' --hdr left right::hlg-peak-nits=10001
expect_error '--hdr-gain ' --hdr --hdr-gain :nan left right
expect_error '--boost-tone ' --boost-tone 0 left right

for opt in hdr-gain sdr-white-nits hlg-peak-nits color-space color-range color-primaries color-trc tone-map-mode tone-map-algorithm boost-tone; do
    expect_error "--$opt expects" --hdr "--$opt" 1:2: left right
done
echo 'PASS per-input CLI options and right-file overrides'

for mode in auto true false; do
    expect_error 'Left: --hdr requires -T off' --nearest-frame-seeking "$mode" --hdr -T on left right
done
expect_error '--nearest-frame-seeking expects auto, true or false' --nearest-frame-seeking on left right

# Discovery works without input files or a PixVQA executable.
help=$("$app" --no-auto-options-file --help 2>&1)
sections=$(printf '%s\n' "$help" | awk '
    { sub(/\r$/, "") }
    /^[[:alpha:]].*:$/ { print }
    /^    -/ && $NF ~ /^--(options-file|no-auto-options-file|mode|time-shift|nearest-frame-seeking|tone-map-mode|hdr|filters|no-auto-filters|scope-size|metrics)$/ { print $NF }
')
expected_sections='General:
--options-file
--no-auto-options-file
Display and interface:
--mode
Playback and comparison:
--time-shift
--nearest-frame-seeking
Color and tone mapping:
--tone-map-mode
HDR playback:
--hdr
Filters and decoding:
--filters
--no-auto-filters
Video scopes:
--scope-size
Quality metrics:
--metrics'
if [ "$sections" != "$expected_sections" ]; then
    echo "Unexpected --help sections or option placement:" >&2
    echo "$sections" >&2
    exit 1
fi

case "$help" in
    *"simplevqa-step="*) echo "Detailed metrics help leaked into --help" >&2; exit 1 ;;
    *"Quality metrics:"*"comma-separated"*"--metrics help"*) ;;
    *) echo "Missing metrics help hint" >&2; exit 1 ;;
esac
metrics_help=$("$app" --no-auto-options-file --metrics help)
case "$metrics_help" in
    *"Ctrl+M"*|*"Alt+M"*|*"--qcs-range"*|*"Use -v"*) echo "Unexpected general help in --metrics help" >&2; exit 1 ;;
    *"video-compare --"*"video-compare --"*) echo "Expected one example in --metrics help" >&2; exit 1 ;;
    "--metrics"*"Individual metrics"*|"Install PixVQA"*"--pixvqa PATH"*) ;;
    *) echo "Missing PixVQA metrics or installation hint" >&2; exit 1 ;;
esac
for item in --metrics-options roi=auto export=off "video-compare --metrics"; do
    case "$metrics_help" in
        *"$item"*) ;;
        *) echo "Missing $item in --metrics help" >&2; exit 1 ;;
    esac
done
expect_error "Unknown metric 'bad/name'" --metrics bad/name left right
expect_error '--metrics-options duration expects a finite number' --metrics-options duration=NaN left right
expect_error '--qcs-range requires lower < upper' --metrics auto --qcs-range psnr=50:30 left right
expect_error '--qcs-range conflicts' --metrics psnr --metrics-options qcs=off --qcs-range psnr=1:2 left right
expect_error "Invalid --metrics-options setting 'export=xml'" --metrics auto --metrics-options export=xml left right
expect_error '--metrics-options export requires' --metrics builtin --metrics-options export=json left right
expect_error '--pixvqa expects an executable path' --pixvqa= left right

# Fail after metrics validation, before input files or a process are opened.
case "$app" in /*) ;; *) app="$PWD/$app";; esac
tmp=$(mktemp -d)
original_directory=$PWD
trap 'cd "$original_directory" && rm -rf "$tmp"' EXIT
cd "$tmp"
if [ "$("$app" 2>&1)" != "$("$app" --help 2>&1)" ]; then
    echo "Expected the same help with no arguments and --help" >&2
    exit 1
fi

echo '--metrics ssim --metrics-options device=cuda:qcs=off' > video-compare.opt
echo '--metrics vmaf --metrics-options threads=1 --pixvqa "my folder/pixvqa"' > first.opt
echo '--metrics psnr --metrics-options qcs=on --qcs-range psnr=30:50' > second.opt
expect_profile() {
    expected=$1
    shift
    if output=$("$app" "$@" --hdr -T on left right 2>&1); then
        echo "Unexpected profile success" >&2
        exit 1
    fi
    case "$output" in
        *"Error: $expected"*) ;;
        *) echo "Expected '$expected' for $*, got '$output'" >&2; exit 1 ;;
    esac
}
expect_profile 'Left: --hdr requires -T off' -o first.opt -o second.opt --metrics-options device=cpu
expect_profile '--qcs-range requires lower < upper' -o first.opt -o second.opt --qcs-range psnr=10:5
expect_profile '--qcs-range conflicts' -o first.opt -o second.opt --metrics-options qcs=off
for option in '--pixvqa /tmp/disallowed' '--pixvqa=/tmp/disallowed'; do
    echo "$option" > video-compare.opt
    expect_profile '--pixvqa is not allowed'
    expect_profile 'Left: --hdr requires -T off' --no-auto-options-file -o video-compare.opt
done
for option in '--metrics-options export=csv' '--metrics-options=threads=1:export=json:qcs=on' '--metrics-options "qcs=off:export=both"'; do
    echo "--metrics vmaf $option" > video-compare.opt
    expect_profile 'PixVQA export is not allowed'
    expect_profile 'Left: --hdr requires -T off' --no-auto-options-file -o video-compare.opt
done
printf '%s\000%s\n' '--metrics vmaf --metrics-options' ' export=both' > video-compare.opt
expect_profile 'NUL byte in options file'
echo '--metrics vmaf --metrics-options export=off' > video-compare.opt
expect_profile 'Left: --hdr requires -T off' --metrics-options export=both
echo 'PASS metrics profiles, precedence and automatic file restrictions'
