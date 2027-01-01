#!/usr/bin/env bash
# Runs programs through one of the backends beside BEAM and compares what they
# print: a spec with its .expected file, an example with the interpreter.
#
#   tools/spec-backend.sh <kex> <browser|native> <jobs> <program>...
#
# spec/<backend>.known lists the programs that do not print the same yet:
# `refused` ones need something the backend does not have, and `differs` ones
# print something else. A program that does worse than its line fails, and so
# does one that does better: fix its line, or delete it. Never add a line to
# make a program pass that did before.
set -uo pipefail

# What the compiler says of a program that it only compiles.
compiled() {
    sed -E -e '/^wrote /d' -e 's/^(Aborted: .*)before compiling/\1before running/'
}

# Writes `same`, `refused` or `differs` to $OUT/<name>/status.
run_one() {
    local file=$1 name=$1 flags=(--no-colors --quiet) args=() dir stem status
    dir="$OUT/$name"
    stem=$(basename "$file" .kex)
    mkdir -p "$dir/built"
    if grep -q '^# kex: allow-mocks' "$file"; then flags+=(--allow-mocks); fi
    read -ra args <<< "$(sed -n 's/^# kex: args //p' "$file" | head -1)"

    if [ -f "${file%.kex}.expected" ]; then
        cp "${file%.kex}.expected" "$dir/expected"
    else
        $LIMIT "$KEX" -R "${flags[@]}" "$file" ${args[@]+"${args[@]}"} \
            > "$dir/expected" 2>&1 < /dev/null
    fi

    "$KEX" -c -P "$BACKEND" "${flags[@]}" -o "$dir/built" "$file" 2>&1 < /dev/null |
        compiled > "$dir/printed"
    if grep -q 'KEXEB-0041' "$dir/printed"; then
        status="refused"
        grep -oE '`[^`]+/[0-9]+`' "$dir/printed" | head -1 | tr -d '`' > "$dir/why"
    else
        if [ -f "$dir/built/$stem.mjs" ]; then
            $LIMIT node "$dir/built/$stem.mjs" ${args[@]+"${args[@]}"} \
                >> "$dir/printed" 2>&1 < /dev/null
        elif [ -x "$dir/built/$stem" ]; then
            $LIMIT "$dir/built/$stem" ${args[@]+"${args[@]}"} \
                >> "$dir/printed" 2>&1 < /dev/null
        fi
        # As $(...) has both: without the newlines at the end.
        if [ "$(cat "$dir/printed")" = "$(cat "$dir/expected")" ]; then
            status="same"
        else
            status="differs"
        fi
    fi
    rm -rf "$dir/built"
    echo "$status" > "$dir/status"
}

if [ "${1:-}" = --one ]; then
    run_one "$2"
    exit 0
fi

export KEX=$1 BACKEND=$2
jobs=$3
shift 3
known="spec/$BACKEND.known"
OUT=$(mktemp -d)
export OUT
trap 'rm -rf "$OUT"' EXIT
LIMIT=""
if command -v timeout > /dev/null; then LIMIT="timeout 60"; fi
export LIMIT

for tool in $([ "$BACKEND" = browser ] && echo node || echo clang); do
    if ! command -v "$tool" > /dev/null; then
        echo "error: the $BACKEND backend's programs need \`$tool\`"
        exit 1
    fi
done

programs=()
for file in "$@"; do
    # Only about the checker; for BEAM or the interpreter alone; or without an
    # end or a display.
    if grep -qE '^# kex: (check-only|types-only|no-check|run-beam|compile-run|interpreter-only|runs-forever|needs-display)' "$file"; then
        continue
    fi
    programs+=("$file")
done
printf '%s\n' "${programs[@]}" | xargs -n 1 -P "$jobs" "$0" --one

same=0 listed=0 wrong=0
for file in "${programs[@]}"; do
    status=$(cat "$OUT/$file/status" 2> /dev/null || echo "not run")
    was=$(awk -F '\t' -v file="$file" '$1 == file { sub(/:.*/, "", $2); print $2 }' "$known")
    if [ "$status" = "${was:-same}" ]; then
        if [ "$status" = same ]; then same=$((same + 1)); else listed=$((listed + 1)); fi
        continue
    fi
    wrong=$((wrong + 1))
    why=$(cat "$OUT/$file/why" 2> /dev/null || true)
    printf '  \033[31m✗\033[0m %s: %s%s, and %s\n' "$file" "$status" "${why:+ ($why)}" \
        "$([ -n "$was" ] && echo "$known says $was" || echo "it is not in $known")"
    if [ "$status" = differs ]; then
        diff "$OUT/$file/printed" "$OUT/$file/expected" | head -10 | sed 's/^/    /'
    fi
    if [ -n "${KNOWN_TO:-}" ] && [ "$status" != same ]; then
        printf '%s\t%s%s\n' "$file" "$status" "${why:+: $why}" >> "$KNOWN_TO"
    fi
done
echo ""
echo "  $BACKEND: $same the same, $listed known not to be, $wrong wrong"
[ "$wrong" -eq 0 ]
