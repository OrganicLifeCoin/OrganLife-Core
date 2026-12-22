#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SOURCE_SCRIPTS_DIR="$SCRIPT_DIR"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
TEST_ROOT="$(mktemp -d)"
trap 'rm -rf "$TEST_ROOT"' EXIT

cp "$REPO_ROOT/configure.ac" "$TEST_ROOT/configure.ac"
touch "$TEST_ROOT/organiclife-1.1.13-win64-setup.exe"

# Load build_all helpers without invoking its main build entry point.
mkdir -p "$TEST_ROOT/scripts"
cp "$SCRIPT_DIR/version.sh" "$TEST_ROOT/scripts/version.sh"
awk '/^main\(\)/{exit} {print}' "$SCRIPT_DIR/build_all.sh" > "$TEST_ROOT/build_all_helpers.sh"
source "$TEST_ROOT/build_all_helpers.sh"
DIST_DIR="$TEST_ROOT/dist"
mkdir -p "$DIST_DIR"

if (REPO_ROOT="$TEST_ROOT" copy_windows_installer); then
    echo "stale installer was accepted" >&2
    exit 1
fi

version="$(get_client_package_version "$TEST_ROOT/configure.ac")"
touch "$TEST_ROOT/OrganicLifeCoin-${version}-win64-setup.exe"
REPO_ROOT="$TEST_ROOT" copy_windows_installer
test -f "$DIST_DIR/OrganicLifeCoin-${version}-win64-setup.exe"

package_script="$SOURCE_SCRIPTS_DIR/build-depends-windows.sh"
grep -Fq 'VERSION="$(get_client_package_version "$REPO_ROOT/configure.ac")"' "$package_script"
if grep -Fq 'git describe --tags --dirty' "$package_script"; then
    echo "Windows package naming still uses git describe" >&2
    exit 1
fi

# Exercise both ZIP builders without invoking a cross-compiler.
awk '/^package_binaries\(\)/{copy=1} /^# Print summary/{exit} copy' "$package_script" > "$TEST_ROOT/package.sh"
(
    cd "$TEST_ROOT"
    REPO_ROOT="$TEST_ROOT"
    source ./package.sh
    log_step() { :; }
    log_info() { :; }
    assert_file_arch() { test -s "$1"; }
    printf '#!/bin/sh\nexit 0\n' > scripts/build-depends-windows.sh
    chmod +x scripts/build-depends-windows.sh
    SKIP_DEPENDS=true
    mkdir release
    executables=(organiclifed.exe organiclife-cli.exe organiclife-tx.exe organiclife-qt.exe)
    for exe in "${executables[@]}"; do
        printf 'stripped %s' "$exe" > "release/$exe"
    done
    package="OrganicLifeCoin-windows-$version"
    mkdir "$package"
    touch "$package/obsolete.exe"
    zip -q "$package.zip" "$package/obsolete.exe"
    package_binaries
    build_windows
    if unzip -Z1 "$package.zip" | grep -q obsolete; then
        echo "Stale file included in Windows package" >&2
        exit 1
    fi
    for exe in "${executables[@]}"; do
        cmp "$package/$exe" "release/$exe"
        unzip -p "$package.zip" "$package/$exe" | cmp - "release/$exe"
        unzip -p "$DIST_DIR/OrganicLife-windows-x86_64-package.zip" "$exe" | cmp - "release/$exe"
    done
    rm release/organiclife-cli.exe
    if package_binaries >/dev/null 2>&1; then
        echo "Missing Windows executable was accepted" >&2
        exit 1
    fi
)
