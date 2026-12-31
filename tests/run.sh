#!/bin/bash
# Runs a test build under Wine: installs the real service in a throwaway Wine prefix, with a throwaway
# key and a local HTTP server instead of GitHub. Needs wine, xvfb, MinGW-w64, python3-cryptography.
# Set SHOT=<path prefix> to also save screenshots of the window.
[ -n "${CLEAN:-}" ] || exec env -i CLEAN=1 HOME="$HOME" PATH="$PATH" SHOT="${SHOT:-}" bash "$0"
set -u
cd "$(dirname "$0")/.."
T=$(mktemp -d); export WINEPREFIX="$T/prefix" WINEDEBUG=-all WINEDLLOVERRIDES="mscoree,mshtml="
unset HTTP_PROXY HTTPS_PROXY http_proxy https_proxy ALL_PROXY all_proxy
CC=x86_64-w64-mingw32-gcc; PF="$WINEPREFIX/drive_c/Program Files"; SRV=
trap 'kill $SRV 2>/dev/null; wineserver -k 2>/dev/null; rm -rf "$T"' EXIT
FAILED=0
ok() { if eval "$2"; then echo "pass  $1"; else echo "FAIL  $1   [${R:-}]"; FAILED=1; fi; }

openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$T/key.pem" 2>/dev/null
openssl genpkey -algorithm EC -pkeyopt ec_paramgen_curve:P-256 -out "$T/other.pem" 2>/dev/null
mkdir -p "$T/inc" "$T/web" "$T/setup" "$T/b"
python3 tools/public_key.py "$T/key.pem" > "$T/inc/test_key.h"
OUT="$T/setup/DevToolsUpdater.exe" CFLAGS="-DTEST_BUILD -I$T/inc" ./build.sh >/dev/null
tool() { # tool <file> <class> <version>: a stand-in tray tool
  mkdir -p "$T/b/$3"
  printf '1 VERSIONINFO\nFILEVERSION %s,0\nBEGIN\nBLOCK "StringFileInfo"\nBEGIN\nBLOCK "040904B0"\nBEGIN\nVALUE "FileVersion", "%s"\nEND\nEND\nEND\n' "${3//./,}" "$3" > "$T/b/v.rc"
  x86_64-w64-mingw32-windres "$T/b/v.rc" -O coff -o "$T/b/v.res"
  $CC -municode -mwindows -Os -s -DCLS="L\"$2\"" -o "$T/b/$3/$1" tests/fake_tool.c "$T/b/v.res" -luser32 -ladvapi32
}
tool AccountSwitcher.exe AccountSwitcher 1.0.0; tool PowerProfileTray.exe PowerProfileTray 1.0.0
tool PowerProfileTray.exe PowerProfileTray 1.1.0; tool PowerProfileTray.exe PowerProfileTray 1.2.0
$CC -municode -Os -s -o "$T/driver.exe" tests/driver.c -luser32 -ladvapi32
publish() { RELEASE_DIR="$T/web" python3 tools/publish.py "$@" >/dev/null; }
publish "$T/key.pem" "$T/b/1.0.0/AccountSwitcher.exe" "$T/b/1.0.0/PowerProfileTray.exe"
python3 tests/server.py "$T/web" & SRV=$!

exec 9>&1
wineboot -i >/dev/null 2>&1; wineserver -k; wineserver -w
Xvfb :77 -screen 0 900x700x24 >/dev/null 2>&1 & XV=$!; export DISPLAY=:77; sleep 1
trap 'kill $SRV $XV 2>/dev/null; wineserver -k 2>/dev/null; rm -rf "$T"' EXIT
S="$PF/Account Switcher/AccountSwitcher.exe"; P="$PF/Power Profile Tray/PowerProfileTray.exe"; U="$PF/Developer Tools Updater/DevToolsUpdater.exe"
d() { wine "$T/driver.exe" "$@" 2>/dev/null | tr -d '\r'; }
result() { d state; }
check() { d check; }     # asks the service to check, waits for a new result, prints it

# keep one process alive so Wine's session stays up
wine "$T/driver.exe" hold >/dev/null 2>&1 & sleep 2
ME=$(d sid); B=S-1-5-21-1-2-3-1001; C=S-1-5-21-1-2-3-1002
wine "$T/setup/DevToolsUpdater.exe" /install 7 $ME S-1-5-18 1; ok "a pair with a system account is refused" "[ $? != 0 ] && [ \"$(d svc)\" = none ]"
wine "$T/setup/DevToolsUpdater.exe" /install 7 $ME $B 1; RC=$?; ok "install succeeds (code $RC)" "[ $RC = 0 ]"
d wait >/dev/null
ok "the updater is in Program Files" "cmp -s '$U' '$T/setup/DevToolsUpdater.exe'"
ok "both tools are installed from the web" "cmp -s '$S' '$T/b/1.0.0/AccountSwitcher.exe' && cmp -s '$P' '$T/b/1.0.0/PowerProfileTray.exe'"
ok "result says an update was installed" "result | grep -q 'An update was installed'"
ok "account switcher is set up for the pair" "[ \"$(d reg 'Software\FakeTool' Install)\" = '/install $ME $B 1 1' ]"
R=$(check); ok "second check finds nothing to do" "grep -q 'up to date' <<<'$R'"

# Per-account setup: an old copy runs from elsewhere, icons are hidden, OneDrive is showing.
cp "$T/b/1.0.0/PowerProfileTray.exe" "$T/setup/PowerProfileTray.exe"
wine "$T/setup/PowerProfileTray.exe" >/dev/null 2>&1 & sleep 2
d icons-seed
timeout 60 wine "$U" /session; sleep 1
ok "old copy replaced by the installed one" "d path PowerProfileTray | grep -qi 'Program Files.Power Profile Tray'"
ok "account switcher started" "[ -n \"$(d pid AccountSwitcher)\" ]"
ok "start with Windows, same form as the tool's own" "d run PowerProfileTray | grep -qxF '\"C:\\Program Files\\Power Profile Tray\\PowerProfileTray.exe\"'"
ok "start with Windows for the switcher, PC-wide only" "! d run AccountSwitcher | grep -q . && d reg 'Software\Microsoft\Windows\CurrentVersion\Run' AccountSwitcher | grep -q on"
ok "icons visible, switcher then power then OneDrive" "[ \"$(d icons)\" = '11 22 50 60 70 33 | 1 1' ]"

d icons-late; timeout 60 wine "$U" /session
ok "a tool added later goes between its neighbours" "[ \"$(d icons)\" = '11 50 60 80 33 | 1 1' ]"
d icons-seed; d unplace

# User choices made later stay.
d run-delete PowerProfileTray; d close PowerProfileTray; sleep 1; timeout 60 wine "$U" /signin; sleep 1
ok "a lost start entry is written again, and the tool started" "d run PowerProfileTray | grep -q 'Program Files' && [ -n \"$(d pid PowerProfileTray)\" ]"
timeout 60 wine "$U" /signin        # confirms the entry
d unplace; d icons-seed; timeout 60 wine "$U" /session; d run-delete PowerProfileTray; d hide; timeout 60 wine "$U" /session
timeout 60 wine "$U" /signin; ok "in order at a later sign-in" "[ \"$(d icons)\" = '11 22 50 60 70 33 | 1 1' ]"
d hide; timeout 60 wine "$U" /signin
ok "an icon hidden by hand later stays hidden" "d icons | grep -q '| 1 0'"
ok "start with Windows turned off by hand stays off" "[ -z \"$(d run PowerProfileTray)\" ]"

# Update while running
publish "$T/key.pem" "$T/b/1.1.0/PowerProfileTray.exe"; PID=$(d pid PowerProfileTray); SPID=$(d pid AccountSwitcher)
R=$(check); ok "update installed while the tool runs" "cmp -s '$P' '$T/b/1.1.0/PowerProfileTray.exe'"
d poke; timeout 100 wine "$U" /session; sleep 1
ok "running tool restarted" "[ -n \"$(d pid PowerProfileTray)\" ] && [ \"$(d pid PowerProfileTray)\" != '$PID' ]"
ok "the other tool wasn't touched" "[ \"$(d pid AccountSwitcher)\" = '$SPID' ]"
d close PowerProfileTray; sleep 1; timeout 60 wine "$U" /session
ok "a tool closed by hand stays closed" "[ -z \"$(d pid PowerProfileTray)\" ]"
check >/dev/null; ok "replaced files are cleaned up" "! ls '$PF'/*/*.old >/dev/null 2>&1"

# Bad releases. Each must leave the installed files alone.
good() { cmp -s "$P" "$T/b/1.1.0/PowerProfileTray.exe" && cmp -s "$S" "$T/b/1.0.0/AccountSwitcher.exe"; }
cp -r "$T/web" "$T/keep"
restore() { rm -rf "$T/web"/*; cp "$T/keep"/* "$T/web/"; }
publish "$T/key.pem" "$T/b/1.2.0/PowerProfileTray.exe"; cp -r "$T/web" "$T/next"
printf X | dd of="$T/web/PowerProfileTray.exe" bs=1 seek=5000 conv=notrunc 2>/dev/null
R=$(check); ok "changed file refused" "good && grep -q \"doesn't match the signed\" <<<\"$R\""
head -c 6000 "$T/next/PowerProfileTray.exe" > "$T/web/PowerProfileTray.exe"
R=$(check); ok "cut-off file refused" "good && grep -q \"doesn't match\" <<<\"$R\""
(cat "$T/next/PowerProfileTray.exe"; echo more) > "$T/web/PowerProfileTray.exe"
R=$(check); ok "file with extra data refused" "good && grep -q \"doesn't match\" <<<\"$R\""
rm "$T/web/PowerProfileTray.exe"; R=$(check); ok "missing file reported" "good && grep -q 'HTTP status 404' <<<\"$R\""
ok "nothing is left in staging" "[ -z \"\$(ls '$PF/Developer Tools Updater/staging')\" ]"
restore; R=$(check); ok "older release refused" "good && grep -q 'older than one already' <<<\"$R\""
sed 's/1\.2\.0/1.3.0/' "$T/next/manifest.txt" > "$T/web/manifest.txt"
R=$(check); ok "edited release list refused" "good && grep -q \"isn't signed\" <<<\"$R\""
rm "$T/web/manifest.txt"; publish "$T/other.pem" "$T/b/1.2.0/PowerProfileTray.exe"
R=$(check); ok "list signed by someone else refused" "good && grep -q \"isn't signed\" <<<\"$R\""
: > "$T/web/manifest.txt"; R=$(check); ok "empty list refused" "good && grep -q \"isn't signed\" <<<\"$R\""
kill $SRV; R=$(check); ok "no connection reported" "good && grep -q \"Couldn't check\" <<<\"$R\""

# Folder source while offline: reinstall from a folder with a release next to the .exe
cp -r "$T/next" "$T/setup/release"
wine "$T/setup/DevToolsUpdater.exe" /install; ok "installing again over itself succeeds" "[ $? = 0 ]"; sleep 6
ok "update from the folder while offline" "cmp -s '$P' '$T/b/1.2.0/PowerProfileTray.exe'"

# Self-update: a broken new version is kept out, a good one goes in and is started again
rm -rf "$T/web"/*; cp "$T/next"/* "$T/web/"; python3 tests/server.py "$T/web" & SRV=$!; sleep 1
cp "$T/b/1.2.0/PowerProfileTray.exe" "$T/b/DevToolsUpdater.exe"
publish "$T/key.pem" "$T/b/DevToolsUpdater.exe"
R=$(check); ok "new updater that fails its self-test is refused" "cmp -s '$U' '$T/setup/DevToolsUpdater.exe' && grep -q 'self-test' <<<\"$R\""
cp "$T/setup/DevToolsUpdater.exe" "$T/b/DevToolsUpdater.exe"; printf 'padding!' >> "$T/b/DevToolsUpdater.exe"
rm "$T/web/DevToolsUpdater.exe"; python3 - "$T" <<'PY'
import os, sys; sys.path.insert(0, "tools"); import publish
t = sys.argv[1]; publish.version = lambda d: "9.9.9"
publish.main(t + "/key.pem", [t + "/b/DevToolsUpdater.exe"], t + "/web")
PY
R=$(check); sleep 1; ok "updater updates itself" "cmp -s '$U' '$T/b/DevToolsUpdater.exe'"
ok "and stops with a failure code so Windows restarts it" "[ \"$(d svc)\" = '1 1467' ] || [ \"$(d svc | cut -c1)\" = 4 ]"

# Choosing tools. Wine may not restart a failed service by itself.
sleep 6; wine sc start DevToolsUpdater >/dev/null 2>&1; sleep 4
d choose 0 0; R=$(check); timeout 60 wine "$U" /session; sleep 1
ok "unticked tool is removed" "[ ! -e '$S' ] && [ -e '$P' ] && grep -q 'unticked were removed' <<<\"$R\""
ok "its own uninstall step ran" "[ \"$(d undone)\" = 1 ]"
ok "the pair is kept for the other tools" "[ \"$(d reg 'Software\AccountSwitcher' Second)\" = $B ]"
ok "it is closed and no longer starts" "[ -z \"$(d pid AccountSwitcher)\" ] && [ -z \"$(d run AccountSwitcher)\" ]"
R=$(check); ok "it stays away, and its folder goes" "[ ! -e '$PF/Account Switcher' ] && grep -q 'up to date' <<<\"$R\""
d choose 0 1; R=$(check); timeout 60 wine "$U" /session; sleep 1
ok "ticking it again brings it back" "[ -e '$S' ] && [ -n \"$(d pid AccountSwitcher)\" ] && d reg 'Software\Microsoft\Windows\CurrentVersion\Run' AccountSwitcher | grep -q on"

# Changing the accounts
wine "$U" /accounts $B $C 0; check >/dev/null; timeout 60 wine "$U" /session; sleep 1
ok "new pair reaches account switcher, one-click off" "[ \"$(d reg 'Software\FakeTool' Install)\" = '/install $B $C 1 0' ]"
ok "tools stop in the account that left" "[ -z \"$(d pid AccountSwitcher)$(d pid PowerProfileTray)\" ] && ! d run AccountSwitcher | grep -q . && [ -e '$S' ]"
wine "$U" /accounts $C $ME 1; check >/dev/null; timeout 60 wine "$U" /session; sleep 1
ok "tools start in the account that joined" "[ -n \"$(d pid AccountSwitcher)\" ] && [ -n \"$(d pid PowerProfileTray)\" ] && d run PowerProfileTray | grep -q ."

wine "$U" /uninstall; ok "uninstall succeeds" "[ $? = 0 ]"
ok "uninstall leaves the tools" "[ -e '$S' ] && [ -e '$P' ]"
ok "uninstall removes service and settings" "[ \"$(d svc)\" = none ] && [ -z \"$(d state)\" ]"
# A copy from another folder, while no installed one exists, is left alone.
d close PowerProfileTray; sleep 1; rm -f "$P"
cp "$T/b/1.0.0/PowerProfileTray.exe" "$T/setup/"; wine "$T/setup/PowerProfileTray.exe" >/dev/null 2>&1 & sleep 2
PID=$(d pid PowerProfileTray); d poke; timeout 60 wine "$T/setup/DevToolsUpdater.exe" /session; sleep 1
ok "a copy the updater didn't install is left alone" "[ -n '$PID' ] && [ \"$(d pid PowerProfileTray)\" = '$PID' ]"
if [ -n "${SHOT:-}" ]; then wine "$T/setup/DevToolsUpdater.exe" & sleep 4; import -window root "$SHOT-1.png"; wine taskkill /f /im DevToolsUpdater.exe >/dev/null 2>&1
  wine "$T/setup/DevToolsUpdater.exe" /install 7 $ME $B 1; sleep 4; wine "$T/setup/DevToolsUpdater.exe" & sleep 4; import -window root "$SHOT-2.png"; fi
exit $FAILED
