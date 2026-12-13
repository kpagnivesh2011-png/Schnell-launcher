#!/bin/sh
# Smoke test for launcher-cli against a temporary tree + XDG dir.
# Usage: sh tests/cli_smoke.sh build/release/launcher-cli
set -eu

BIN=${1:?usage: cli_smoke.sh PATH_TO_LAUNCHER_CLI}
TMP=$(mktemp -d /tmp/opencode/launcher-cli-smoke-XXXXXX)
trap 'rm -rf "$TMP"' EXIT INT TERM

mkdir -p "$TMP/tree/sub" "$TMP/data/applications"
printf 'hello smoke world\n' > "$TMP/tree/sub/hello.txt"
printf '*.log\n' > "$TMP/tree/.gitignore"
printf 'ignored\n' > "$TMP/tree/skip.log"
cat > "$TMP/data/applications/smoke.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=SmokeApp
GenericName=Smoke Application
Exec=/bin/true
EOF

COMMON="--db $TMP/index.sqlite --root $TMP/tree --app-dir $TMP/data --wait-for-scan"

# single query: application found, timing + index stats visible
OUT=$($BIN $COMMON --query SmokeApp 2>"$TMP/stats.txt")
echo "$OUT" | grep -q "SmokeApp"
echo "$OUT" | grep -Eq "elapsed_ms=[0-9]"
grep -q "# index" "$TMP/stats.txt"
grep -q "entries=" "$TMP/stats.txt"

# file found through the scanner/index path
OUT=$($BIN $COMMON --query hello.txt 2>/dev/null)
echo "$OUT" | grep -q "hello.txt"

# stdin mode: calculator, explicit web, and absent-local fallback
OUT=$(printf '2+2\n?hello\nzxqwabsent\n' | $BIN $COMMON --stdin 2>/dev/null)
echo "$OUT" | grep -q "\[calculator\] 4"
echo "$OUT" | grep -q "\[web\] Search Google for \"hello\""
echo "$OUT" | grep -q "\[web\] Search Google for \"zxqwabsent\""
echo "$OUT" | grep -Eq "elapsed_ms=[0-9]"

# ignored files never appear
if echo "$OUT" | grep -q "skip.log"; then
	echo "cli_smoke: ignored file leaked into results" >&2
	exit 1
fi

# repeat timing summary goes to stderr
$BIN $COMMON --query SmokeApp --repeat 3 >/dev/null 2>"$TMP/bench.txt"
grep -q "# bench repeats=3" "$TMP/bench.txt"

echo "cli_smoke: ok"
