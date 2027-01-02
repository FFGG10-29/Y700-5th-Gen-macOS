#!/usr/bin/env bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Unified repository verification script for Lenovo Legion Tab Y700 5th Gen (TB-323FU / baldur).
#
# Usage:
#   tools/check-repo.sh              # Run all lint/static checks + host unit tests
#   tools/check-repo.sh --quick      # Run fast lint/static/contract checks only (skip ASan/UBSan host tests)
#   tools/check-repo.sh --tests-only # Run host test suites only
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

MODE="all"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --quick)
      MODE="quick"
      shift
      ;;
    --tests-only)
      MODE="tests"
      shift
      ;;
    -h|--help)
      sed -n '3,9p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
      exit 0
      ;;
    *)
      echo "Unknown option: $1 (expected --quick, --tests-only, or --help)" >&2
      exit 2
      ;;
  esac
done

TMPDIR_CHECK="$(mktemp -d)"
trap 'rm -rf "$TMPDIR_CHECK"' EXIT

collect_shell_scripts() {
  python3 - "$ROOT" <<'PY'
import pathlib, sys

root = pathlib.Path(sys.argv[1])
skip_dirs = {".git", "xnu-kit", "build", "dist", "inputs", "__pycache__"}
results = []

def walk(d: pathlib.Path) -> None:
    for entry in sorted(d.iterdir()):
        if entry.is_dir():
            if entry.name in skip_dirs:
                continue
            walk(entry)
        elif entry.is_file():
            rel = entry.relative_to(root).as_posix()
            if entry.suffix == ".sh":
                results.append(rel)
            elif not entry.suffix and rel.startswith(("tools/", "firmware/")):
                try:
                    first = entry.read_bytes().splitlines()[0].decode("utf-8", errors="ignore")
                except Exception:
                    continue
                if first.startswith("#!") and ("/sh" in first or " sh" in first or "bash" in first):
                    results.append(rel)

walk(root)
for r in results:
    print(r)
PY
}

run_lint() {
  echo "=== [lint 1/7] Board contract, UEFI memory map & baldur-osk Info.plist ==="
  python3 "$ROOT/tools/check-board-contract.py"
  python3 "$ROOT/firmware/baldur/validate_memory_map.py"
  python3 - "$ROOT/tools/baldur-osk/Info.plist" <<'PY'
import pathlib, plistlib, sys
p = pathlib.Path(sys.argv[1])
info = plistlib.loads(p.read_bytes())
assert info.get("CFBundleIdentifier") == "org.baldur.osk", f"unexpected CFBundleIdentifier: {info.get('CFBundleIdentifier')!r}"
assert info.get("CFBundleExecutable") == "baldur-osk", f"unexpected CFBundleExecutable: {info.get('CFBundleExecutable')!r}"
mic = info.get("NSMicrophoneUsageDescription", "")
assert isinstance(mic, str) and len(mic.strip()) >= 8, "missing NSMicrophoneUsageDescription"
print("PASS: baldur-osk Info.plist valid (org.baldur.osk + NSMicrophoneUsageDescription).")
PY

  echo "=== [lint 2/7] Python syntax (py_compile) & AST unused-import check ==="
  python3 - "$ROOT" <<'PY'
import ast
import pathlib
import py_compile
import sys

root = pathlib.Path(sys.argv[1])
skip_dirs = {".git", "xnu-kit", "build", "dist", "inputs", "__pycache__"}
py_files = []

def walk(d: pathlib.Path) -> None:
    for entry in sorted(d.iterdir()):
        if entry.is_dir():
            if entry.name in skip_dirs:
                continue
            walk(entry)
        elif entry.is_file() and entry.suffix == ".py":
            py_files.append(entry)

walk(root)

errors = []
for p in py_files:
    rel = p.relative_to(root).as_posix()
    try:
        py_compile.compile(str(p), doraise=True)
    except py_compile.PyCompileError as exc:
        errors.append(f"py_compile failed for {rel}: {exc}")
        continue

    src = p.read_text(encoding="utf-8")
    lines = src.splitlines()
    tree = ast.parse(src, filename=rel)
    imports = []
    for node in ast.walk(tree):
        if isinstance(node, ast.Import):
            line_txt = lines[node.lineno - 1] if 0 < node.lineno <= len(lines) else ""
            if "noqa" in line_txt:
                continue
            for alias in node.names:
                name = alias.asname or alias.name.split(".")[0]
                imports.append((node.lineno, name))
        elif isinstance(node, ast.ImportFrom):
            if node.module == "__future__":
                continue
            line_txt = lines[node.lineno - 1] if 0 < node.lineno <= len(lines) else ""
            if "noqa" in line_txt:
                continue
            for alias in node.names:
                if alias.name == "*":
                    continue
                name = alias.asname or alias.name
                imports.append((node.lineno, name))

    used = {node.id for node in ast.walk(tree) if isinstance(node, ast.Name)}
    for lineno, name in imports:
        if name not in used:
            errors.append(f"unused import in {rel}:{lineno}: {name}")

if errors:
    print("\n".join(errors), file=sys.stderr)
    sys.exit(1)

print(f"PASS: {len(py_files)} project Python files compiled with zero unused imports.")
PY

  echo "=== [lint 3/7] Shell script syntax check (sh -n / bash -n) ==="
  local sh_count=0
  local sh_script shebang
  while IFS= read -r sh_script; do
    [ -n "$sh_script" ] || continue
    shebang="$(head -n 1 "$ROOT/$sh_script" || true)"
    case "$shebang" in
      *bash*)
        bash -n "$ROOT/$sh_script"
        ;;
      *)
        sh -n "$ROOT/$sh_script"
        ;;
    esac
    sh_count=$((sh_count + 1))
  done < <(collect_shell_scripts)
  echo "PASS: $sh_count shell scripts passed syntax check."

  echo "=== [lint 4/7] Markdown relative-link check ==="
  python3 - "$ROOT" <<'PY'
import pathlib
import re
import sys
from urllib.parse import unquote

root = pathlib.Path(sys.argv[1])
md_files = []
for name in ("README.md", "PORTING_STATUS.md", "AGENTS.md"):
    p = root / name
    if p.is_file():
        md_files.append(p)
docs_dir = root / "docs"
if docs_dir.is_dir():
    md_files.extend(sorted(docs_dir.rglob("*.md")))

link_re = re.compile(r'!?\[[^\]]*\]\(([^)]+)\)')
broken = []

for md in md_files:
    rel_md = md.relative_to(root).as_posix()
    in_fence = False
    for lineno, line in enumerate(md.read_text(encoding="utf-8").splitlines(), 1):
        stripped = line.strip()
        if stripped.startswith("```"):
            in_fence = not in_fence
            continue
        if in_fence:
            continue
        clean = re.sub(r"`[^`]*`", "", line)
        for m in link_re.finditer(clean):
            raw = m.group(1).strip()
            if not raw or raw.startswith(("#", "http://", "https://", "mailto:", "file://", "tel:")):
                continue
            target = raw.split()[0].split("#", 1)[0]
            if not target:
                continue
            target_path = unquote(target)
            if not (md.parent / target_path).exists():
                broken.append(f"{rel_md}:{lineno}: broken link -> {target}")

if broken:
    print("Broken relative markdown links found:", file=sys.stderr)
    print("\n".join(broken), file=sys.stderr)
    sys.exit(1)

print(f"PASS: {len(md_files)} markdown files have valid relative links.")
PY

  echo "=== [lint 5/7] Legacy codename guard ==="
  python3 - "$ROOT" <<'PY'
import pathlib
import re
import sys

root = pathlib.Path(sys.argv[1])
token = "er" + "hai"
allowed_repo = "unixnu-" + token
url_re = re.compile(r"https?://\S+")
skip_suffixes = {
    ".dtb", ".bin", ".img", ".pyc", ".rgb", ".efi",
    ".png", ".jpg", ".jpeg", ".gif", ".ico", ".pdf",
    ".o", ".a", ".dylib",
}
targets = (
    "boards",
    "tools",
    "docs",
    "firmware",
    "kernel",
    "patches",
    "README.md",
    "PORTING_STATUS.md",
    "AGENTS.md",
)

hits = []
for entry in targets:
    tp = root / entry
    if tp.is_file():
        paths = [tp]
    elif tp.is_dir():
        paths = sorted(p for p in tp.rglob("*") if p.is_file())
    else:
        continue
    for p in paths:
        if p.suffix.lower() in skip_suffixes or "__pycache__" in p.parts:
            continue
        txt = url_re.sub("", p.read_text(encoding="utf-8", errors="ignore"))
        rel = p.relative_to(root).as_posix()
        for lineno, line in enumerate(txt.splitlines(), 1):
            low = line.lower()
            if token in low and "origin:" not in low and allowed_repo not in low:
                hits.append(f"{rel}:{lineno}: {line.strip()[:120]}")

if hits:
    print(f"Unexpected legacy '{token}' references found:", file=sys.stderr)
    print("\n".join(hits[:30]), file=sys.stderr)
    sys.exit(1)

print(f"PASS: zero unexpected legacy '{token}' references.")
PY

  echo "=== [lint 6/7] Host C compile check (-Wall -Wextra -Wshadow -Werror) ==="
  local cc_bin="${CC:-}"
  if [ -z "$cc_bin" ]; then
    if command -v gcc >/dev/null 2>&1; then
      cc_bin="gcc"
    else
      cc_bin="cc"
    fi
  fi
  "$cc_bin" -O2 -Wall -Wextra -Wshadow -Werror -o "$TMPDIR_CHECK/b_slot_guard_host" "$ROOT/tools/tests/b_slot_guard_host.c"
  "$cc_bin" -O2 -Wall -Wextra -Wshadow -Werror -o "$TMPDIR_CHECK/baldur-set-tries1" "$ROOT/tools/baldur-set-tries1.c"
  if [ -f "$ROOT/tools/baldur-pack-sensors.c" ]; then
    "$cc_bin" -O2 -Wall -Wextra -Wshadow -Werror -o "$TMPDIR_CHECK/baldur-pack-sensors" "$ROOT/tools/baldur-pack-sensors.c"
  fi
  echo "PASS: host C utilities compiled cleanly with -Wall -Wextra -Wshadow -Werror ($cc_bin)."

  echo "=== [lint 7/7] Optional shellcheck ==="
  if command -v shellcheck >/dev/null 2>&1; then
    local sc_count=0
    local sc_script sc_shebang sc_dialect
    while IFS= read -r sc_script; do
      [ -n "$sc_script" ] || continue
      sc_shebang="$(head -n 1 "$ROOT/$sc_script" || true)"
      case "$sc_shebang" in
        *bash*) sc_dialect="bash" ;;
        *) sc_dialect="sh" ;;
      esac
      shellcheck -S error -s "$sc_dialect" "$ROOT/$sc_script"
      sc_count=$((sc_count + 1))
    done < <(collect_shell_scripts)
    echo "PASS: shellcheck (-S error) passed on $sc_count scripts."
  else
    echo "SKIP: shellcheck not installed."
  fi
}

run_tests() {
  echo "=== [test] B-slot firmware guard & GPT safety tests ==="
  sh "$ROOT/tools/tests/test_b_slot_guard.sh"
  sh "$ROOT/tools/tests/test_b_slot_gpt.sh"

  echo "=== [test] Dual-boot GUI install script tests ==="
  bash "$ROOT/tools/baldur-boot-gui/tests/test_install.sh"

  echo "=== [test] Boot image repacker tests ==="
  python3 "$ROOT/tools/tests/test_repack_baldur_boot.py"

  if [ -f "$ROOT/tools/tests/test_baldur_status.sh" ]; then
    echo "=== [test] baldur-status host tests ==="
    bash "$ROOT/tools/tests/test_baldur_status.sh"
  fi

  echo "=== [test] Baldur driver & userland ASan/UBSan host unit tests ==="
  bash "$ROOT/tools/run-baldur-host-tests.sh"
}

case "$MODE" in
  quick)
    run_lint
    echo "ALL QUICK REPO CHECKS PASSED."
    ;;
  tests)
    run_tests
    echo "ALL REPO HOST TESTS PASSED."
    ;;
  all)
    run_lint
    run_tests
    echo "ALL REPO CHECKS AND HOST TESTS PASSED."
    ;;
esac
