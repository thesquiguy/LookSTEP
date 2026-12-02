#!/bin/sh
# Parallel meshing scheduler and OCCT thread-safety checks.
#
#   Tests/step_parallel_meshing_tests.sh            scheduler + OCCT checks
#   STEPLOOK_TSAN=1 Tests/step_parallel_meshing_tests.sh   same, under ThreadSanitizer
#
# The scheduler test needs only a C++20 compiler. The OCCT test links the
# Homebrew OpenCascade the app builds against (or OCCT_ROOT if set) and is
# skipped, with a message, when OCCT is not installed.
set -eu

repo_dir="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
scratch_dir="$(mktemp -d "${TMPDIR:-/tmp}/step-parallel-meshing-tests.XXXXXX")"
trap 'rm -rf "$scratch_dir"' EXIT HUP INT TERM

cxx="${CXX:-c++}"
flags="-std=c++20 -O2 -g -pthread -Wall -Wextra"
if [ "${STEPLOOK_TSAN:-0}" = "1" ]; then
  flags="$flags -O1 -fsanitize=thread"
fi

# shellcheck disable=SC2086
"$cxx" $flags "$repo_dir/Tests/StepParallelMeshingTests.cpp" \
  -o "$scratch_dir/StepParallelMeshingTests"
"$scratch_dir/StepParallelMeshingTests"

occt_root="${OCCT_ROOT:-}"
if [ -z "$occt_root" ] && command -v brew >/dev/null 2>&1; then
  occt_root="$(brew --prefix opencascade 2>/dev/null || true)"
fi
if [ -z "$occt_root" ] && [ -d /usr/include/opencascade ]; then
  occt_root=/usr
fi
if [ -z "$occt_root" ] || [ ! -d "$occt_root/include/opencascade" ]; then
  echo "SKIP: OpenCascade not found; set OCCT_ROOT to run the OCCT thread-safety check"
  exit 0
fi
occt_lib="$occt_root/lib"
if [ ! -d "$occt_lib" ] || ! ls "$occt_lib"/libTKMesh.* >/dev/null 2>&1; then
  occt_lib="$(dirname "$(find "$occt_root/lib" -name 'libTKMesh.*' | head -n 1)")"
fi

# shellcheck disable=SC2086
"$cxx" $flags -w \
  -isystem "$occt_root/include/opencascade" \
  "$repo_dir/Tests/StepParallelMeshingOCCTTests.cpp" \
  -L "$occt_lib" -Wl,-rpath,"$occt_lib" \
  -lTKMesh -lTKFillet -lTKBO -lTKPrim -lTKTopAlgo -lTKGeomAlgo -lTKBRep \
  -lTKGeomBase -lTKG3d -lTKG2d -lTKMath -lTKernel \
  -o "$scratch_dir/StepParallelMeshingOCCTTests"
"$scratch_dir/StepParallelMeshingOCCTTests" "${STEPLOOK_MESH_TEST_PARTS:-120}" 4
