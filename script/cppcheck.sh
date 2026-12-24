#!/bin/bash

# Run cppcheck whole-program analysis on first-party sources
#
# Complements clang-tidy: cppcheck sees every first-party source in one pass,
# so its unusedFunction check can flag functions with no caller anywhere in
# the project -- something a per-translation-unit tool cannot do. The scan
# includes examples/ and tests/ so public API entry points have visible
# callers; anything unusedFunction still flags is dead beyond the API surface.

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"

if ! command -v cppcheck &> /dev/null; then
    echo "Error: cppcheck not found (brew install cppcheck / apt-get install cppcheck)"
    exit 1
fi

cd "$ROOT_DIR"

# Skip the OpenCore fork (see below) and every directory git ignores: build
# output and local development folders
IGNORED=(-i src/opencore-mp3dec)
while IFS= read -r -d '' path; do
    if [[ "$path" == */ ]]; then
        IGNORED+=(-i "${path%/}")
    fi
done < <(git ls-files -z --others --ignored --exclude-standard --directory)

# Suppressions:
#   src/opencore-mp3dec -- third-party fork, not linted here (matches the -w
#       build convention and clang-tidy exclusions)
#   useStlAlgorithm -- raw loops are often clearer; stylistic nag
#   functionStatic on the public header -- accessors that return format
#       constants (get_bit_depth, get_bytes_per_sample, ...) are instance
#       methods by API design, matching get_sample_rate()/get_channels()
#   missingInclude* -- system and ESP-IDF headers are not resolvable here;
#       cppcheck analyzes without them
#
# examples/ compiles against ESP-IDF headers cppcheck can't see; that only
# shallows the analysis of those files, it doesn't produce false positives.
cppcheck \
    --enable=warning,style,unusedFunction \
    --std=c++14 \
    --inline-suppr \
    --quiet \
    --error-exitcode=1 \
    --suppress=missingIncludeSystem \
    --suppress=missingInclude \
    --suppress='*:src/opencore-mp3dec/*' \
    --suppress=useStlAlgorithm \
    --suppress='functionStatic:include/micro_mp3/*' \
    "${IGNORED[@]}" \
    -I include \
    -I src/opencore-mp3dec \
    src \
    host_examples \
    tests \
    examples

echo "cppcheck passed"
