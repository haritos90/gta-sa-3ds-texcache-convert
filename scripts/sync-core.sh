#!/usr/bin/env bash
# Synchronize and verify shared ETC1 encoder sources against gta-sa-3ds.
set -euo pipefail

UPSTREAM_REPO="haritos90/gta-sa-3ds"
REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
MANIFEST="$REPO_ROOT/core/UPSTREAM_SYNC"

# Canonical dest:src pairs copied verbatim from gta-sa-3ds.
SYNC_PAIRS=(
    "core/texcache/etc1_fast.cpp:port/3ds/texcache/etc1_fast.cpp"
    "core/texcache/etc1_fast.h:port/3ds/texcache/etc1_fast.h"
    "core/texcache/texcache.h:port/3ds/texcache/texcache.h"
    "core/texcache/texcache_convert.cpp:port/3ds/texcache/texcache_convert.cpp"
    "core/texcache/texcache_generate.cpp:port/3ds/texcache/texcache_generate.cpp"
    "core/texcache/texcache_generate.h:port/3ds/texcache/texcache_generate.h"
    "core/texcache/texcache_pack.cpp:port/3ds/texcache/texcache_pack.cpp"
    "core/rg_etc1/VENDOR.md:thirdparty/rg_etc1/VENDOR.md"
    "core/rg_etc1/rg_etc1.cpp:thirdparty/rg_etc1/rg_etc1.cpp"
    "core/rg_etc1/rg_etc1.h:thirdparty/rg_etc1/rg_etc1.h"
)

usage() {
    printf '%s\n' \
        "Usage:" \
        "  scripts/sync-core.sh --check [GTASA_3DS_DIR]" \
        "  scripts/sync-core.sh --sync <GTASA_3DS_DIR>"
}

sha256_file() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | awk '{print $1}'
    else
        shasum -a 256 "$1" | awk '{print $1}'
    fi
}

is_expected_dest() {
    local target="$1" pair dest
    for pair in "${SYNC_PAIRS[@]}"; do
        dest="${pair%%:*}"
        if [ "$dest" = "$target" ]; then
            return 0
        fi
    done
    return 1
}

do_check() {
    local upstream_dir="${1:-}"
    local line line_no=0 count=0
    local recorded_repo="" recorded_commit=""
    local hash rel actual pair dest src expected_hash
    local seen=""

    if [ ! -f "$MANIFEST" ]; then
        printf 'FAIL: missing manifest %s\n' "$MANIFEST" >&2
        return 1
    fi

    while IFS= read -r line || [ -n "$line" ]; do
        line_no=$((line_no + 1))
        if [ "$line_no" -eq 1 ]; then
            recorded_repo="$line"
            continue
        fi
        if [ "$line_no" -eq 2 ]; then
            recorded_commit="$line"
            continue
        fi
        if [ -z "$line" ]; then
            printf 'FAIL: unexpected blank line at %s:%d\n' "$MANIFEST" "$line_no" >&2
            return 1
        fi
        if [[ ! "$line" =~ ^([0-9a-f]{64})[[:space:]][[:space:]](.+)$ ]]; then
            printf 'FAIL: malformed entry at %s:%d: %s\n' "$MANIFEST" "$line_no" "$line" >&2
            return 1
        fi
        hash="${BASH_REMATCH[1]}"
        rel="${BASH_REMATCH[2]}"
        if ! is_expected_dest "$rel"; then
            printf 'FAIL: unexpected file listed in %s: %s\n' "$MANIFEST" "$rel" >&2
            return 1
        fi
        if printf '%s\n' "$seen" | grep -Fxq "$rel"; then
            printf 'FAIL: duplicate entry in %s: %s\n' "$MANIFEST" "$rel" >&2
            return 1
        fi
        seen="${seen}${rel}"$'\n'
        count=$((count + 1))

        if [ ! -f "$REPO_ROOT/$rel" ]; then
            printf 'FAIL: missing synced file %s\n' "$rel" >&2
            return 1
        fi
        actual=$(sha256_file "$REPO_ROOT/$rel")
        if [ "$actual" != "$hash" ]; then
            printf 'FAIL: digest mismatch for %s\n  manifest: %s\n  actual:   %s\n' "$rel" "$hash" "$actual" >&2
            return 1
        fi
    done < "$MANIFEST"

    if [ "$recorded_repo" != "repo=$UPSTREAM_REPO" ]; then
        printf 'FAIL: invalid repo header in %s: %s\n' "$MANIFEST" "$recorded_repo" >&2
        return 1
    fi
    if [[ ! "$recorded_commit" =~ ^commit=[0-9a-f]{40}$ ]]; then
        printf 'FAIL: invalid commit header in %s: %s\n' "$MANIFEST" "$recorded_commit" >&2
        return 1
    fi
    if [ "$count" -ne "${#SYNC_PAIRS[@]}" ]; then
        printf 'FAIL: expected %d manifest entries, found %d\n' "${#SYNC_PAIRS[@]}" "$count" >&2
        return 1
    fi

    # Reject stray files placed inside synced core directories.
    while IFS= read -r file_path; do
        rel="${file_path#"$REPO_ROOT/"}"
        if ! is_expected_dest "$rel"; then
            printf 'FAIL: untracked extra file in synced core directory: %s\n' "$rel" >&2
            return 1
        fi
    done < <(find "$REPO_ROOT/core/texcache" "$REPO_ROOT/core/rg_etc1" -maxdepth 1 -type f ! -name '.DS_Store')

    if [ -n "$upstream_dir" ]; then
        if [ ! -d "$upstream_dir" ]; then
            printf 'FAIL: upstream directory not found: %s\n' "$upstream_dir" >&2
            return 1
        fi
        for pair in "${SYNC_PAIRS[@]}"; do
            dest="${pair%%:*}"
            src="${pair#*:}"
            if [ ! -f "$upstream_dir/$src" ]; then
                printf 'FAIL: missing upstream source file: %s\n' "$upstream_dir/$src" >&2
                return 1
            fi
            if ! cmp -s "$REPO_ROOT/$dest" "$upstream_dir/$src"; then
                expected_hash=$(sha256_file "$upstream_dir/$src")
                actual=$(sha256_file "$REPO_ROOT/$dest")
                printf 'FAIL: byte mismatch vs upstream for %s (%s)\n  local:    %s\n  upstream: %s\n' \
                    "$dest" "$src" "$actual" "$expected_hash" >&2
                return 1
            fi
        done
        printf 'sync-core: PASS (%d files match UPSTREAM_SYNC and %s)\n' "${#SYNC_PAIRS[@]}" "$upstream_dir"
    else
        printf 'sync-core: PASS (%d files match UPSTREAM_SYNC at %s)\n' "${#SYNC_PAIRS[@]}" "${recorded_commit#commit=}"
    fi
}

do_sync() {
    local upstream_dir="$1"
    local commit pair dest src tmp_manifest digest

    if [ ! -d "$upstream_dir" ]; then
        printf 'FAIL: upstream directory not found: %s\n' "$upstream_dir" >&2
        return 1
    fi
    commit=$(git -C "$upstream_dir" rev-parse HEAD)
    if [[ ! "$commit" =~ ^[0-9a-f]{40}$ ]]; then
        printf 'FAIL: could not determine git HEAD commit in %s\n' "$upstream_dir" >&2
        return 1
    fi

    for pair in "${SYNC_PAIRS[@]}"; do
        src="${pair#*:}"
        if [ ! -f "$upstream_dir/$src" ]; then
            printf 'FAIL: missing upstream source file: %s\n' "$upstream_dir/$src" >&2
            return 1
        fi
    done

    mkdir -p "$REPO_ROOT/core/texcache" "$REPO_ROOT/core/rg_etc1"
    tmp_manifest=$(mktemp "$REPO_ROOT/core/UPSTREAM_SYNC.XXXXXX")
    trap 'rm -f "$tmp_manifest"' EXIT

    {
        printf 'repo=%s\n' "$UPSTREAM_REPO"
        printf 'commit=%s\n' "$commit"
        for pair in "${SYNC_PAIRS[@]}"; do
            dest="${pair%%:*}"
            src="${pair#*:}"
            cp "$upstream_dir/$src" "$REPO_ROOT/$dest"
            digest=$(sha256_file "$REPO_ROOT/$dest")
            printf '%s  %s\n' "$digest" "$dest"
        done
    } > "$tmp_manifest"

    mv "$tmp_manifest" "$MANIFEST"
    trap - EXIT
    do_check "$upstream_dir"
}

if [ "$#" -lt 1 ]; then
    usage >&2
    exit 2
fi

case "$1" in
    --check)
        if [ "$#" -gt 2 ]; then
            usage >&2
            exit 2
        fi
        do_check "${2:-}"
        ;;
    --sync)
        if [ "$#" -ne 2 ]; then
            usage >&2
            exit 2
        fi
        do_sync "$2"
        ;;
    -h|--help)
        usage
        ;;
    *)
        usage >&2
        exit 2
        ;;
esac
