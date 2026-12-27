#!/bin/bash
# Copy non-system macOS dylibs required by an installed ski executable into a
# package-local lib directory and rewrite Mach-O install names to use @rpath.
# Uses Bash 3.2-compatible syntax because /bin/bash on macOS is 3.2.
set -euo pipefail

if [ "$#" -lt 2 ]; then
    echo "usage: bundle_macos_deps.sh <binary> <destination> [rpath]" >&2
    exit 2
fi

binary="$1"
destination="$2"
install_rpath="${3:-@executable_path/../lib/ski}"

if [ ! -f "$binary" ]; then
    echo "bundle_macos_deps: missing binary: $binary" >&2
    exit 1
fi
for tool in otool install_name_tool codesign; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "bundle_macos_deps: $tool is required" >&2
        exit 1
    fi
done

mkdir -p "$destination"
main_bin_dir=$(cd "$(dirname "$binary")" && pwd)

is_system_path() {
    case "$1" in
        /usr/lib/*|/System/Library/*|/Library/Apple/*) return 0 ;;
        *) return 1 ;;
    esac
}

resolve_dependency() {
    dep="$1"
    current="$2"
    case "$dep" in
        @loader_path/*)
            printf '%s/%s\n' "$(cd "$(dirname "$current")" && pwd)" \
                "${dep#@loader_path/}"
            return 0
            ;;
        @executable_path/*)
            printf '%s/%s\n' "$main_bin_dir" "${dep#@executable_path/}"
            return 0
            ;;
        @rpath/*)
            name="${dep#@rpath/}"
            if [ -f "$destination/$name" ]; then
                printf '%s/%s\n' "$destination" "$name"
                return 0
            fi
            for directory in /opt/homebrew/lib /opt/homebrew/opt/*/lib \
                             /usr/local/lib /usr/local/opt/*/lib; do
                if [ -f "$directory/$name" ]; then
                    printf '%s/%s\n' "$directory" "$name"
                    return 0
                fi
            done
            return 1
            ;;
        *)
            if [ -f "$dep" ]; then
                printf '%s\n' "$dep"
                return 0
            fi
            return 1
            ;;
    esac
}

files=("$binary")
queue_index=0
copied=0

while [ "$queue_index" -lt "${#files[@]}" ]; do
    file="${files[$queue_index]}"
    queue_index=$((queue_index + 1))
    is_main=0
    if [ "$file" = "$binary" ]; then
        is_main=1
    fi

    # A dylib's otool -L output includes its own install name as the first
    # dependency line; never try to bundle/resolve the library's own id.
    file_id=$(otool -D "$file" 2>/dev/null | sed -n '2p' || true)

    # Capture the dependency list before install_name_tool mutates the file.
    dependencies=$(otool -L "$file" | tail -n +2 | awk '{print $1}')
    while IFS= read -r dep; do
        [ -n "$dep" ] || continue
        if is_system_path "$dep"; then
            continue
        fi
        if [ -n "$file_id" ] && [ "$dep" = "$file_id" ]; then
            continue
        fi
        if ! source_path=$(resolve_dependency "$dep" "$file"); then
            echo "bundle_macos_deps: cannot resolve $dep referenced by $file" >&2
            exit 1
        fi
        if is_system_path "$source_path"; then
            continue
        fi
        base=$(basename "$source_path")
        if [ ! -f "$destination/$base" ]; then
            cp -f "$source_path" "$destination/$base"
            chmod 644 "$destination/$base"
            files+=("$destination/$base")
            copied=$((copied + 1))
        fi
        install_name_tool -change "$dep" "@rpath/$base" "$file"
    done <<< "$dependencies"

    if [ "$is_main" = "1" ]; then
        if ! otool -l "$file" | grep -Fq "path $install_rpath "; then
            install_name_tool -add_rpath "$install_rpath" "$file"
        fi
    else
        base=$(basename "$file")
        install_name_tool -id "@rpath/$base" "$file"
        if ! otool -l "$file" | grep -Fq "path @loader_path "; then
            install_name_tool -add_rpath "@loader_path" "$file" 2>/dev/null || true
        fi
    fi
    codesign --force --sign - "$file" >/dev/null
done

# Verify every non-system dependency now uses @rpath.
for file in "${files[@]}"; do
    while IFS= read -r dep; do
        [ -n "$dep" ] || continue
        if is_system_path "$dep"; then
            continue
        fi
        case "$dep" in
            @rpath/*|@loader_path/*|@executable_path/*) ;;
            *)
                echo "bundle_macos_deps: unrewritten dependency $dep in $file" >&2
                exit 1
                ;;
        esac
    done <<< "$(otool -L "$file" | tail -n +2 | awk '{print $1}')"
done

echo "bundle_macos_deps: copied $copied dylibs into $destination and ad-hoc signed Mach-O files"
