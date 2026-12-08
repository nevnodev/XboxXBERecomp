#!/bin/bash
# build.sh: the headless harness exe of one image, on Linux or macOS with clang
#   -r repo (holding sdk/ and src/)   -g generated folder of the image   -o out folder
#   -n exe name (default: the generated folder's name)
#   -x regex of sources to leave out (repeatable)   -e extra source file (repeatable)
#   -G folder for the generated objects (default <out>/gen), shared between builds of the same generated code
# env: CXX (clang++), JOBS (cores), HOST_FLAGS (more flags for the host sources: a game's release define),
#      ARCH (macOS: arm64 or x86_64, default the machine's)
# Leaves out the window, SDL input, XAudio2 and D3D12 parts of the runtime and the sources of the repo's other images
# (src/<name> for each other folder beside the generated one); the harness supplies their stand ins.
# Paths may hold spaces; runs on the bash 3.2 macOS ships.
set -e
EXCL=(); EXTRA=()
while getopts r:g:o:n:x:e:G: opt; do
    case $opt in
        r) REPO=$OPTARG ;; g) GEN=$OPTARG ;; o) OUT=$OPTARG ;; n) EXE=$OPTARG ;;
        x) EXCL+=("$OPTARG") ;; e) EXTRA+=("$(cd "$(dirname "$OPTARG")" && pwd)/$(basename "$OPTARG")") ;; G) GEN_OBJ=$OPTARG ;;
        *) sed -n 2,9p "$0"; exit 2 ;;
    esac
done
[ -n "$REPO" ] && [ -n "$GEN" ] && [ -n "$OUT" ] || { sed -n 2,9p "$0"; exit 2; }
abs() { (cd "$1" && pwd -P); }
REPO=$(abs "$REPO"); GEN=$(abs "$GEN"); mkdir -p "$OUT"; OUT=$(abs "$OUT")
EXE=${EXE:-$(basename "$GEN")}; GEN_OBJ=${GEN_OBJ:-$OUT/gen}; mkdir -p "$GEN_OBJ" "$OUT/host"
H=$(abs "$(dirname "$0")"); RT=$REPO/sdk/runtime
CXX=${CXX:-clang++}
JOBS=${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}

# the target: x86-64-v2 on an x86 host as on Windows; macOS builds one architecture per call (lipo joins them)
case "$(uname -s)" in
    Darwin)
        ARCH=${ARCH:-$(uname -m)}
        TARGET="-arch $ARCH -mmacosx-version-min=13.0"
        [ "$ARCH" = x86_64 ] && TARGET="$TARGET -march=x86-64-v2"
        LIBS="" ;;
    *)
        TARGET="-march=x86-64-v2"
        LIBS="-lpthread" ;;
esac
BASE="-std=c++20 $TARGET -fno-strict-aliasing"
HOSTFLAGS=(-O1 -g -I"$REPO/src" -I"$RT" -I"$GEN" -I"$H" -I"$H/compat" -DXBE_RAW_VERTICES=${RAW:-0} -DXBE_RENDER_THREAD=${RT_THREAD:-0})
hash8() { cksum | cut -c1-8; }

# generated code, an object rebuilt only when its partition is newer
export CXX BASE RT GEN GEN_OBJ GEN_OPT
find "$GEN" -maxdepth 1 \( -name 'x86_recomp.*.cpp' -o -name x86_func_mapping.cpp \) -print0 | xargs -0 -P "$JOBS" -n 1 sh -c '
    f=$1; o="$GEN_OBJ/$(basename "$f" .cpp).o"; [ "$o" -nt "$f" ] && exit 0
    echo "compile $(basename "$f")"
    $CXX $BASE ${GEN_OPT:--O1} -g0 -w -I"$RT" -I"$GEN" -c "$f" -o "$o.tmp" && mv "$o.tmp" "$o"' sh

# the host sources, one per line
list=$OUT/host/sources.txt
others=$(ls "$GEN/.." | grep -vx "$(basename "$GEN")" | paste -sd'|' - || true)
{
    ls "$RT"/*/*.cpp | grep -Ev "/runtime/app/|/core/input.cpp|/core/wheel.cpp|/gpu/d3d12.cpp|/gpu/d3d11.cpp|/gpu/d3d_common.cpp|/gpu/vulkan.cpp|/audio/xaudio2.cpp"
    ls "$REPO"/src/*/*.cpp | grep -Ev "/src/(${others:-^$})/" || true
    ls "$H"/*.cpp
    for e in ${EXTRA[@]+"${EXTRA[@]}"}; do echo "$e"; done
} > "$list.tmp"
for x in ${EXCL[@]+"${EXCL[@]}"}; do grep -Ev -- "$x" "$list.tmp" > "$list.x" || true; mv "$list.x" "$list.tmp"; done
mv "$list.tmp" "$list"

# host objects, keyed by the flags; rebuilt when the source or any header of the repo, harness or image is newer
stamp=$(echo "$BASE ${HOSTFLAGS[*]} ${HOST_FLAGS:-}" | hash8)
newest=$( (find "$RT" "$REPO/src" "$H" -name '*.h'; echo "$GEN/image_symbols.h") | tr '\n' '\0' | xargs -0 ls -t | head -1)
export OUT stamp newest HOST_FLAGS
export HOSTFLAGS_STR=$(printf '%q ' "${HOSTFLAGS[@]}")
objs=$OUT/host/objects.txt; : > "$objs"
while IFS= read -r f; do
    echo "$OUT/host/$(echo "${f#/}" | tr '/ ' '__' | sed "s/\.cpp$/.$stamp.o/")" >> "$objs"
done < "$list"
tr '\n' '\0' < "$list" | xargs -0 -P "$JOBS" -n 1 bash -c '
    f=$1; o="$OUT/host/$(echo "${f#/}" | tr "/ " "__" | sed "s/\.cpp$/.$stamp.o/")"
    [ "$o" -nt "$f" ] && [ "$o" -nt "$newest" ] && exit 0
    echo "compile $f"
    rm -f "$o"
    eval "flags=($HOSTFLAGS_STR)"
    $CXX $BASE "${flags[@]}" ${HOST_FLAGS:-} -c "$f" -o "$o"' bash
gens=()
while IFS= read -r -d '' g; do gens+=("$g"); done < <(find "$GEN_OBJ" -maxdepth 1 -name '*.o' -print0)
hosts=()
while IFS= read -r o; do hosts+=("$o"); done < "$objs"
$CXX $TARGET -o "$OUT/$EXE" "${hosts[@]}" "${gens[@]}" $LIBS
echo "built $OUT/$EXE"
