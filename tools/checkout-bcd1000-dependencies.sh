#!/bin/bash
set -euo pipefail

for component in "$@"; do
    case "$component" in
        wine) url=https://github.com/ssig33/bcd-wine.git ;;
        FEX) url=https://github.com/ssig33/bcd-fex.git ;;
        dxmt) url=https://github.com/ssig33/bcd-dxmt.git ;;
        *) echo "Unexpected dependency: $component" >&2; exit 1 ;;
    esac
    pin=$(git ls-tree HEAD -- "$component" | awk '$1 == "160000" { print $3 }')
    [[ "$pin" =~ ^[0-9a-f]{40}$ ]]

    git init -q "$component"
    git -C "$component" fetch --no-tags --depth 1 "$url" "$pin"
    git -C "$component" checkout -q --detach FETCH_HEAD
    test "$(git -C "$component" rev-parse HEAD)" = "$pin"

    if [[ -f "$component/.gitmodules" ]]; then
        paths=()
        while read -r key path; do
            case "$path" in
                External/fex-*-bins) ;;
                *) paths+=("$path") ;;
            esac
        done < <(git -C "$component" config -f .gitmodules --get-regexp '^submodule\..*\.path$')
        if (( ${#paths[@]} )); then
            git -C "$component" -c protocol.file.allow=never submodule update --init --recursive --depth 1 -- "${paths[@]}"
        fi
    fi
done
