#!/usr/bin/env bash
# fix-driver.sh - one-shot clean reload of the avmcv710 kernel driver.
#
# Unbind the USB interface first to disconnect the capture card and video
# node. An open capture file can pin the module until the client closes it.
#
#   sudo ./fix-driver.sh                    # audio enabled by default
#   sudo ./fix-driver.sh avm_audio=0        # video-only module
#
# If the working tree has a build (./avmcv710.ko) whose srcversion differs from
# the installed module, this script installs the tree build first, so running
# it right after an edit always brings up the new code instead of silently
# reloading the previous one.
#
set -u

MOD="avmcv710"
DRV="/sys/bus/usb/drivers/$MOD"

[ "$(id -u)" -eq 0 ] || { echo "run as root (sudo ./fix-driver.sh)"; exit 1; }

fail() { echo "FAIL: $*"; exit 1; }

# --- 0. install the working tree's build if it differs from the installed one
# modprobe loads whatever lives under /lib/modules, NOT this directory.  Right
# after an edit + `make`, the tree has a fresh ./avmcv710.ko while the installed
# module is still the previous build, so reloading without installing silently
# brings back the OLD code (the classic "why didn't my fix take" trap).  Detect
# the mismatch and install the tree build first.
here="$(cd "$(dirname "$0")" && pwd)"
built_src=""
if [ -f "$here/avmcv710.ko" ]; then
	built_src="$(modinfo -F srcversion "$here/avmcv710.ko" 2>/dev/null)"
	inst_src="$(modinfo -F srcversion "$MOD" 2>/dev/null)"
	if [ -z "$built_src" ] || [ "$built_src" != "$inst_src" ]; then
		echo "installed $MOD is ${inst_src:-unknown}; installing tree build ${built_src:-without srcversion}"
		make -C "$here" KDIR="/lib/modules/$(uname -r)/build" install >/dev/null \
			|| fail "make install failed"
		depmod "$(uname -r)" || fail "depmod failed"
	else
		echo "installed $MOD already matches the tree build ($built_src)"
	fi
elif [ -f "$here/avmcv710.ko.zst" ]; then
	built_src="$(modinfo -F srcversion "$here/avmcv710.ko.zst" 2>/dev/null)"
	module_dir="/lib/modules/$(uname -r)/updates"
	if [ ! -f "$module_dir/avmcv710.ko.zst" ] || [ "$here/avmcv710.ko.zst" -nt "$module_dir/avmcv710.ko.zst" ]; then
		echo "installing $here/avmcv710.ko.zst to $module_dir..."
		install -D -m 0644 "$here/avmcv710.ko.zst" "$module_dir/avmcv710.ko.zst" \
			|| fail "module install failed"
		depmod "$(uname -r)" || fail "depmod failed"
	fi
else
	echo "note: no module build in $here; reloading the installed module as-is"
fi
expected_src="${built_src:-$(modinfo -F srcversion "$MOD" 2>/dev/null)}"

# --- 1. close OBS first, unconditionally ---------------------------------
# OBS retries its capture source, so it can grab /dev/video0 in the gap
# between "check who holds it" and "unbind" - and an open fd keeps the video
# device alive, deferring the vdev release (and thus, on the OLD build, the
# module pin).  Kill it up front so unbind+rmmod have a stable window.
if pgrep -x obs >/dev/null; then
	echo "closing obs (it retries the capture source and can grab /dev/video0 mid-unbind)..."
	pkill -TERM -x obs || true; sleep 2
	pgrep -x obs >/dev/null && { echo "obs did not exit; force-killing"; pkill -KILL -x obs || true; sleep 1; }
fi

# --- 2. locate the bound CV710 interface (USB 07ca:0710, one interface) ----
intf=""
for i in /sys/bus/usb/devices/*/*:1.0; do
	[ -d "$i" ] || continue
	case "$(readlink -f "$i/driver" 2>/dev/null || true)" in
		*"$MOD") intf="${i##*/}"; break ;;
	esac
done
[ -n "$intf" ] && echo "found interface $intf bound to $MOD" || echo "note: no interface is bound to $MOD today"

# --- 3. unbind the USB interface -------------------------------------------
if [ -n "$intf" ] && [ -w "$DRV/unbind" ]; then
	echo "unbinding $intf (disconnects video and ALSA capture)..."
	echo "$intf" > "$DRV/unbind" || fail "unbind of $intf failed"
	sleep 2
fi

# --- 4. unload the old module ----------------------------------------------
# Allow clients time to close any capture files after disconnect.
echo "unloading $MOD..."
ref_prev=""
for n in $(seq 1 20); do
	lsmod | grep -q "^$MOD " || { echo "module already gone"; break; }
	ref="$(cat /sys/module/$MOD/refcnt 2>/dev/null || echo '?')"
	[ "$ref" != "$ref_prev" ] && echo "  refcnt=$ref (attempt $n/20)"
	ref_prev="$ref"
	rmmod "$MOD" 2>/dev/null && { echo "rmmod ok"; break; }
	sleep 1
done

if lsmod | grep -q "^$MOD "; then
	ref="$(cat /sys/module/$MOD/refcnt 2>/dev/null || echo '?')"
	fail "rmmod still fails (refcnt=$ref). Close clients holding capture files and retry."
fi

# --- 5. load the module (audio enabled by default) -------------------------
echo "loading $MOD $* ..."
modprobe "$MOD" "$@" || fail "modprobe $MOD $* failed"
sleep 1

# --- 6. verify ---------------------------------------------------------------
echo "--- verification ---"
params="/sys/module/$MOD/parameters"
audio_enabled="$(cat "$params/avm_audio" 2>/dev/null)"
audio_id="$(cat "$params/avm_audio_id" 2>/dev/null)"
audio_id="${audio_id:-AVMCV710}"
if grep -Fxq -- "$audio_id" /proc/asound/card[0-9]*/id 2>/dev/null; then
	case "$audio_enabled" in
		N) echo "WARN: $audio_id sound card registered with audio disabled" ;;
		*) echo "OK: $audio_id sound card registered" ;;
	esac
else
	case "$audio_enabled" in
		Y) echo "WARN: $audio_id sound card missing with audio enabled" ;;
		N) echo "OK: audio disabled, no $audio_id sound card registered" ;;
		*) echo "WARN: unable to verify audio registration" ;;
	esac
fi
[ -e /dev/video0 ] && echo "OK: /dev/video0 present" || echo "WARN: /dev/video0 missing"
src="$(cat "/sys/module/$MOD/srcversion" 2>/dev/null)"
echo "module srcversion: ${src:-n/a} (expected ${expected_src:-n/a})"
if [ -n "$src" ] && [ -n "$expected_src" ] && [ "$src" != "$expected_src" ]; then
	echo "WARN: loaded module srcversion differs from the expected build"
fi
lsmod | grep "^$MOD "
echo "--- recent avmcv710 log lines:"
journalctl -k -b --no-pager 2>/dev/null | grep -E "avmcv710" | tail -3
echo "done."
