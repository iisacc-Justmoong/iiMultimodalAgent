#!/usr/bin/env bash
set -euo pipefail
# Use the same native packages for the build, installed consumer and Python import.
unset CPATH CPLUS_INCLUDE_PATH DYLD_LIBRARY_PATH DYLD_FRAMEWORK_PATH DYLD_FALLBACK_LIBRARY_PATH \
    DYLD_VERSIONED_LIBRARY_PATH DYLD_VERSIONED_FRAMEWORK_PATH
if [[ $# -ne 0 ]]; then
    echo "Usage: INSTALL_PREFIX=... CMAKE_PREFIX_PATH=... QT_PREFIX_PATH=... ./install.sh" >&2
    exit 2
fi
source_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
install_prefix="${INSTALL_PREFIX:-$HOME/.local/SDK/iiMultimodalAgent}"
jobs="${BUILD_JOBS:-4}"
python="${PYTHON:-python3}"
mkdir -p "$source_dir/build/tmp" "$source_dir/build/ccache" "$source_dir/resources/.state"
export TMPDIR="$source_dir/build/tmp" CCACHE_DIR="$source_dir/build/ccache"
build_dir="$("$python" -B "$source_dir/tools/BuildHost.py" agent "$install_prefix" "$jobs")"
ctest --test-dir "$build_dir" -C Release --parallel 1 --output-on-failure --no-tests=error
CMAKE_INSTALL_ALWAYS=1 cmake --install "$build_dir" --config Release --prefix "$install_prefix"
consumer_dir="$("$python" -B "$source_dir/tools/BuildHost.py" consumer "$install_prefix" "$jobs")"
ctest --test-dir "$consumer_dir" -C Release --parallel 1 --output-on-failure --no-tests=error
if grep -Eq '^IIMULTIMODALAGENT_BUILD_PYTHON:[^=]+=(ON|TRUE|YES|1)$' "$build_dir/CMakeCache.txt"; then
    TMPDIR="$source_dir/resources/.state" "$python" -B "$source_dir/tests/harness/PythonTests.py" \
        "$install_prefix/lib/iiMultimodalAgent/python"
fi
