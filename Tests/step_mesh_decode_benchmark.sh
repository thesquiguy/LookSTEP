#!/bin/bash
# Compare the archive decoder with the released version, using identical local cache entries.
set -euo pipefail
repo_dir="$(cd "$(dirname "$0")/.." && pwd)"
scratch_dir="$(mktemp -d "${TMPDIR:-/tmp}/lookstep-decode.XXXXXX")"
trap 'rm -rf "$scratch_dir"' EXIT

if (( $# == 0 )); then
    shopt -s nullglob
    cache_dir="$HOME/Library/Containers/com.local.stepviewer.StepLook.StepLookPreview/Data/Library/Caches/LookSTEP/PreviewCache"
    set -- "$cache_dir"/*.stlc
fi
if (( $# == 0 )); then
    echo "Open a STEP file in Finder Quick Look first, or pass one or more .stlc paths." >&2
    exit 2
fi

src="$repo_dir/Sources/StepSceneCache"
git -C "$repo_dir" show v0.1.2:Sources/StepSceneCache/StepMeshArchive.swift > "$scratch_dir/StepMeshArchive.swift"
for version in v0.1.2 checkout; do
    decoder="$src/StepMeshArchive.swift"
    if [[ "$version" == v0.1.2 ]]; then decoder="$scratch_dir/StepMeshArchive.swift"; fi
    xcrun swiftc -O -D STEP_CACHE_TESTING -parse-as-library \
        -module-cache-path "$scratch_dir/ModuleCache" \
        "$src/StepCaliperHandoff.swift" "$src/StepSourceComplexityScan.swift" \
        "$src/StepPreviewImportBudget.swift" "$decoder" "$src/StepPreviewCache.swift" \
        "$repo_dir/Tests/StepMeshDecodeBenchmark.swift" -o "$scratch_dir/probe"
    echo "$version"
    "$scratch_dir/probe" "$@"
done
