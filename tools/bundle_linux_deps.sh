#!/usr/bin/env bash
# Copy non-system shared libraries required by an installed ski executable into
# a package-local lib directory.  The executable is built with an $ORIGIN
# RPATH pointing at ../<libdir>/ski, so copies are found without touching the
# user's environment.
set -euo pipefail

if [ "$#" -lt 2 ]; then
    echo "usage: bundle_linux_deps.sh <binary> <destination> [rpath]" >&2
    exit 2
fi

binary="$1"
destination="$2"

if [ ! -f "$binary" ]; then
    echo "bundle_linux_deps: missing binary: $binary" >&2
    exit 1
fi
if ! command -v ldd >/dev/null 2>&1; then
    echo "bundle_linux_deps: ldd is required" >&2
    exit 1
fi

mkdir -p "$destination"
ldd_output=$(LC_ALL=C ldd "$binary")
if printf '%s\n' "$ldd_output" | grep -q 'not found'; then
    echo "bundle_linux_deps: unresolved dependency for $binary:" >&2
    printf '%s\n' "$ldd_output" >&2
    exit 1
fi

copied=0
while IFS= read -r line; do
    [ -n "$line" ] || continue
    case "$line" in
        *"=>"*) path="${line#*=> }" ;;
        *) path="$line" ;;
    esac
    path="${path%% (0x*}"
    path="${path%% (*}"
    path=$(printf '%s' "$path" | sed 's/^[[:space:]]*//;s/[[:space:]]*$//')
    [ -n "$path" ] || continue
    name="${path##*/}"

    # The C runtime and loader must come from the target system.  Everything
    # else (libstdc++, Boost, libuv, PCRE2, zlib, Brotli, libffi, ...) is
    # bundled so the archive works on a machine without development packages.
    case "$name" in
        linux-vdso.so.*|ld-linux*.so.*|libc.so.*|libm.so.*|libpthread.so.*|libdl.so.*|librt.so.*|libresolv.so.*|libutil.so.*|libnsl.so.*|libanl.so.*)
            continue
            ;;
    esac

    if [ ! -f "$path" ]; then
        echo "bundle_linux_deps: missing resolved library: $path" >&2
        exit 1
    fi
    if [ ! -f "$destination/$name" ]; then
        cp -L "$path" "$destination/$name"
        chmod 644 "$destination/$name"
        copied=$((copied + 1))
    fi
done <<< "$ldd_output"

echo "bundle_linux_deps: copied $copied shared libraries into $destination"
