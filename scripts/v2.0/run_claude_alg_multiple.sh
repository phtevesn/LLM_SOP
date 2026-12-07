#!/usr/bin/env bash

set -euo pipefail

usage() {
    cat <<'EOF'
Usage: run_claude_alg_multiple.sh --runs COUNT [run_claude_alg.py options...]

Run run_claude_alg.py COUNT times. Any options after --runs are passed through
to the Python script.
EOF
}

runs=""
python_args=()

while [[ $# -gt 0 ]]; do
    case "$1" in
        --runs|-n)
            if [[ $# -lt 2 ]]; then
                echo "error: $1 requires a count" >&2
                exit 2
            fi
            runs="$2"
            shift 2
            ;;
        --help|-h)
            usage
            exit 0
            ;;
        *)
            python_args+=("$1")
            shift
            ;;
    esac
done

if [[ -z "$runs" || ! "$runs" =~ ^[1-9][0-9]*$ ]]; then
    echo "error: --runs must be a positive integer" >&2
    usage >&2
    exit 2
fi

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"

for ((run = 1; run <= runs; run++)); do
    echo "=== Run $run/$runs ==="
    python3 "$script_dir/run_claude_alg.py" "${python_args[@]}"
done
