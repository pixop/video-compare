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
