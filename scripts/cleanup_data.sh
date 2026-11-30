#!/usr/bin/env bash
# Free disk space by deleting downloaded / derived market data.
#
#   scripts/cleanup_data.sh                # dry run: show what would be deleted
#   scripts/cleanup_data.sh --yes          # delete data/raw/ and data/derived/ (after safety checks)
#   scripts/cleanup_data.sh --bin-only --yes
#                                          # delete only uncompressed *.bin files (biggest; rebuild
#                                          # from the .gz with: gzip -dc X.gz > X.bin)
#   scripts/cleanup_data.sh --yes --force  # delete without the safety checks
#
# Only ever deletes inside data/raw/ and data/derived/ (gitignored, re-creatable
# from data/MANIFEST.md + scripts/download_itch.sh). Never touches code,
# results/, research/ or the manifest.
#
# Safety checks (skipped with --force, not needed for --bin-only):
#   1. every results/... path cited in RESULTS_LOG.md exists and is tracked by git
#   2. no uncommitted changes under results/, research/, RESULTS_LOG.md, data/MANIFEST.md
#   3. local HEAD has been pushed to its upstream (so results survive on GitHub)
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd -P)"
cd "$ROOT"

YES=0; FORCE=0; BIN_ONLY=0
for a in "$@"; do
  case "$a" in
    --yes) YES=1 ;;
    --force) FORCE=1 ;;
    --bin-only) BIN_ONLY=1 ;;
    -h|--help) sed -n '2,19p' "$0"; exit 0 ;;
    *) echo "unknown option: $a (see --help)"; exit 2 ;;
  esac
done

# ---- what to delete ----
TARGETS=()
if [[ $BIN_ONLY -eq 1 ]]; then
  while IFS= read -r f; do TARGETS+=("$f"); done < <(find data/raw data/derived -type f -name '*.bin' 2>/dev/null)
else
  for d in data/raw data/derived; do [[ -d "$d" ]] && TARGETS+=("$d"); done
fi
if [[ ${#TARGETS[@]} -eq 0 ]]; then echo "Nothing to delete."; exit 0; fi

echo "Would delete:"
find "${TARGETS[@]}" -type f -exec du -h {} + | sort -h | sed 's/^/  /'
echo "Total: $(du -shc "${TARGETS[@]}" | tail -1 | cut -f1)"
echo "Disk before: $(df -h . | tail -1 | awk '{print $4 " free of " $2}')"

# ---- safety checks ----
if [[ $BIN_ONLY -eq 0 && $FORCE -eq 0 ]]; then
  fail=0
  # Cited paths may contain shell wildcards (e.g. latency_*.txt): expand them,
  # and require at least one match.
  while read -r pat; do
    matches=()
    while IFS= read -r m; do matches+=("$m"); done < <(compgen -G "$pat" || true)
    if [[ ${#matches[@]} -eq 0 ]]; then echo "CHECK FAILED: cited result missing: $pat"; fail=1; continue; fi
    for f in "${matches[@]}"; do
      if [[ -z "$(git ls-files -- "$f")" ]]; then echo "CHECK FAILED: cited result not committed: $f"; fail=1; fi
    done
  done < <(grep -oE 'results/[A-Za-z0-9_./*-]+' RESULTS_LOG.md 2>/dev/null | sed 's:[/.]$::' | sort -u)

  dirty="$(git status --porcelain -- results research RESULTS_LOG.md data/MANIFEST.md 2>/dev/null || true)"
  if [[ -n "$dirty" ]]; then echo "CHECK FAILED: uncommitted result changes:"; echo "$dirty"; fail=1; fi

  if upstream="$(git rev-parse --abbrev-ref --symbolic-full-name '@{u}' 2>/dev/null)"; then
    git fetch -q "${upstream%%/*}" 2>/dev/null || echo "warning: could not fetch $upstream; using last known state"
    ahead="$(git rev-list --count "$upstream"..HEAD)"
    if [[ "$ahead" != "0" ]]; then echo "CHECK FAILED: $ahead local commit(s) not pushed to $upstream"; fail=1; fi
  else
    echo "CHECK FAILED: no upstream branch; push results first"; fail=1
  fi

  if [[ $fail -ne 0 ]]; then
    echo "Refusing to delete. Fix the checks above (commit + push results), or use --force."
    exit 1
  fi
  echo "All safety checks passed."
fi

if [[ $YES -ne 1 ]]; then echo "Dry run only. Add --yes to delete."; exit 0; fi

# ---- delete (only paths that resolve inside data/raw or data/derived) ----
for t in "${TARGETS[@]}"; do
  real="$(cd "$(dirname "$t")" && pwd -P)/$(basename "$t")"
  case "$real" in
    "$ROOT"/data/raw|"$ROOT"/data/derived|"$ROOT"/data/raw/*|"$ROOT"/data/derived/*) rm -rf -- "$real" ;;
    *) echo "skipping unexpected path: $real" ;;
  esac
done
echo "Deleted."
echo "Disk after:  $(df -h . | tail -1 | awk '{print $4 " free of " $2}')"
[[ $BIN_ONLY -eq 0 ]] && echo "Re-create with scripts/download_itch.sh <file> (names and SHA-256 in data/MANIFEST.md)."
exit 0
