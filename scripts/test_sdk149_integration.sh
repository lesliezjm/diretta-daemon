#!/bin/sh

set -eu

repo_dir=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

find_sdk() {
    requested=$1
    package=$2

    if [ -n "$requested" ]; then
        printf '%s\n' "$requested"
        return 0
    fi

    for candidate in \
        "$repo_dir/../../diretta-deps/$package" \
        "$repo_dir/../$package" \
        "$repo_dir/$package"; do
        if [ -d "$candidate" ]; then
            printf '%s\n' "$candidate"
            return 0
        fi
    done

    echo "SDK package $package not found; set the corresponding DIRETTA_SDK_*_PATH variable" >&2
    exit 1
}

sdk149=$(find_sdk "${DIRETTA_SDK_149_PATH:-}" DirettaHostSDK_149_8)
sdk148=$(find_sdk "${DIRETTA_SDK_148_PATH:-}" DirettaHostSDK_148_13)

run_make() {
    make -C "$repo_dir" "$@"
}

clean_build() {
    run_make DIRETTA_SDK_PATH="$sdk149" clean
}

clean_build
run_make ARCH_NAME=x64-linux-15v3 DIRETTA_SDK_PATH="$sdk149" NOLOG=1

version_output=$("$repo_dir/bin/DirettaRenderer" --version)
printf '%s\n' "$version_output"
printf '%s\n' "$version_output" | grep -F 'SDK package: 149_8'
printf '%s\n' "$version_output" | grep -F 'SDK release: 149'
printf '%s\n' "$version_output" | grep -F 'SDK variant: x64-linux-15v3'
printf '%s\n' "$version_output" | grep -F 'SDK logging: disabled'

run_make ARCH_NAME=x64-linux-15v3 DIRETTA_SDK_PATH="$sdk149" NOLOG=1 verify-build-info

clean_build
if run_make ARCH_NAME=x64-linux-15v3 DIRETTA_SDK_PATH="$sdk148" NOLOG=1; then
    echo "SDK148 was accepted by the SDK149 baseline build" >&2
    exit 1
fi

clean_build
run_make ARCH_NAME=x64-linux-15v3 DIRETTA_SDK_PATH="$sdk149" NOLOG=1
run_make ARCH_NAME=x64-linux-15v3 DIRETTA_SDK_PATH="$sdk149" NOLOG=1 test

echo "SDK149 integration checks passed"
