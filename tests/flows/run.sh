#!/bin/bash
# Runs flow tests against the INSTALLED gnome-software, which must be built
# with -Dui_trace=true, and checks each trace with check.py. See README.md.
#
# usage: run.sh [--log DIR] [--headless] (--all | FLOW...)
#   FLOW is a name such as f3-uninstall, or a path to a .flow file.
#   --headless runs each flow in a headless Mutter (headless-session.sh).
# env:   GS_BIN                the application (default: gnome-software)
#        FLOW_HEADLESS         the same as --headless
#        MESA_SHADER_CACHE_DIR the GPU shader cache, kept across flows
#                              (default: ~/.cache/gnome-software-flow-tests/)
#        FLOW_SESSION_WRAPPER  runs each flow in its own session; it must
#                              provide a session bus and a display
#                              (default: dbus-run-session --, which needs a
#                              display already)
#        FLOW_TIME_SCALE       multiplies the time bounds (default: 1)
#        FLOWS                 comma separated names, instead of arguments
#        FLOW_FRAME_BUDGET_MS  the longest a frame may take (default: 250;
#                              empty to only report the longest)
#        FLOW_REPLAY           flow-replay from the build (-Dui_trace): replays
#                              each flow's store messages and checks them
#        FLOW_NO_RETRY         set to run a flow which fails only on the frame
#                              budget (I5) once, instead of again
# exit:  0 all flows passed or failed as expected, 1 otherwise
set -u
here=$(dirname "$(readlink -f "$0")")
log=
flows=()

while [ $# -gt 0 ]; do
	case $1 in
	--log) log=$2; shift 2 ;;
	--headless) FLOW_HEADLESS=1; shift ;;
	--all) for f in "$here"/*.flow; do flows+=("$f"); done; shift ;;
	--one) shift; one=$1; shift ;;
	*) flows+=("$1"); shift ;;
	esac
done
if [ -n "${FLOWS:-}" ]; then
	IFS=, read -r -a names <<<"$FLOWS"
	for n in "${names[@]}"; do flows+=("$n"); done
fi
[ -n "$log" ] || log=$(mktemp -d /tmp/gs-flows-XXXXXX)
export FLOW_FRAME_BUDGET_MS=${FLOW_FRAME_BUDGET_MS-250}
mkdir -p "$log"

# Each flow gets a fresh XDG_CACHE_HOME, and with it a cold shader cache of
# the GPU driver: its first frames would then measure compiling shaders
# against the frame budget. Mesa's cache persists across flows and runs.
if [ -z "${MESA_SHADER_CACHE_DIR:-}" ]; then
	export MESA_SHADER_CACHE_DIR="${XDG_CACHE_HOME:-$HOME/.cache}/gnome-software-flow-tests/mesa-shader-cache"
fi
mkdir -p "$MESA_SHADER_CACHE_DIR"

# --headless: each flow in a headless compositor of its own (headless-session.sh)
if [ -n "${FLOW_HEADLESS:-}" ] && [ -z "${FLOW_SESSION_WRAPPER:-}" ]; then
	FLOW_SESSION_WRAPPER="dbus-run-session -- $here/headless-session.sh"
fi

flow_path () {
	case $1 in
	*.flow) readlink -f "$1" ;;
	*) ls "$here"/"$1"*.flow 2>/dev/null | head -1 ;;
	esac
}

# The value of <key> in the [flatpak] group of a flow file
flatpak_key () {
	sed -n '/^\[flatpak\]/,/^\[/p' "$1" | sed -n "s/^$2=//p" | head -1
}

# The value of <key> in the [window] group of a flow file: size=360x780, that
# of the window, text_scale=1.5, how large its text is, and locale=de_DE.UTF-8,
# its language, which the system needs to have
window_key () {
	sed -n '/^\[window\]/,/^\[/p' "$1" | sed -n "s/^$2=//p" | head -1
}

# For a flow with a [flatpak] group instead of a [catalog]: the real Flatpak
# plugin, with a user installation which has the test repository of
# plugins/flatpak/tests named by remote= as its remote "test", the apps of
# installed= (space separated IDs) installed from it, and the plugin's test
# delays of metadata_delay_ms=, list_delay_ms=, install_tail_ms=,
# silo_rebuild_ms= and refresh_delay_ms=. remote_without_summary= adds
# another remote of that name, a copy of the repository without its
# summary, which flatpak can never download data for.
setup_flatpak () {
	local flow=$1 tmp=$2 remote without_summary id
	remote=$(flatpak_key "$flow" remote)
	tar -C "$tmp" -xzf "$here/../../plugins/flatpak/tests/flatpakrepos.tar.gz" "$remote/repo" || return 1

	# an empty system installation of its own: flatpak creates the
	# repository of a user installation, but not of a system one
	XDG_DATA_HOME=$tmp/system flatpak --user remotes || return 1
	export FLATPAK_SYSTEM_DIR=$tmp/system/flatpak
	# the exported desktop files, as flatpak's profile script adds them
	export XDG_DATA_DIRS=$XDG_DATA_HOME/flatpak/exports/share:${XDG_DATA_DIRS:-/usr/local/share:/usr/share}
	flatpak --user remote-add --no-gpg-verify test "file://$tmp/$remote/repo" || return 1
	flatpak --user update --noninteractive --appstream test || return 1
	without_summary=$(flatpak_key "$flow" remote_without_summary)
	if [ -n "$without_summary" ]; then
		# remote-add wants the summary, so it goes after
		cp -r "$tmp/$remote/repo" "$tmp/$without_summary" || return 1
		flatpak --user remote-add --no-gpg-verify "$without_summary" "file://$tmp/$without_summary" || return 1
		rm -rf "$tmp/$without_summary"/summar* || return 1
	fi
	for id in $(flatpak_key "$flow" installed); do
		flatpak --user install --noninteractive test "$id" || return 1
	done

	export GS_TEST_FLATPAK_METADATA_DELAY_MS GS_TEST_FLATPAK_LIST_DELAY_MS GS_TEST_FLATPAK_INSTALL_TAIL_MS
	export GS_TEST_FLATPAK_SILO_REBUILD_MS GS_TEST_FLATPAK_REFRESH_DELAY_MS
	GS_TEST_FLATPAK_METADATA_DELAY_MS=$(flatpak_key "$flow" metadata_delay_ms)
	GS_TEST_FLATPAK_LIST_DELAY_MS=$(flatpak_key "$flow" list_delay_ms)
	GS_TEST_FLATPAK_INSTALL_TAIL_MS=$(flatpak_key "$flow" install_tail_ms)
	GS_TEST_FLATPAK_SILO_REBUILD_MS=$(flatpak_key "$flow" silo_rebuild_ms)
	GS_TEST_FLATPAK_REFRESH_DELAY_MS=$(flatpak_key "$flow" refresh_delay_ms)
	export GNOME_SOFTWARE_PLUGINS_ALLOWLIST=appstream,flatpak,generic-updates,hardcoded-blocklist,os-release,provenance,provenance-license
}

# The value of <key> in the [atoll-updates] group of a flow file, with the
# name of this boot for BOOT and the time for NOW
atoll_key () {
	sed -n '/^\[atoll-updates\]/,/^\[/p' "$1" | sed -n "s/^$2=//p" | head -1 |
		sed "s/BOOT/$(cat /proc/sys/kernel/random/boot_id)/g; s/NOW/$(date +%s)/g"
}

# For a flow with an [atoll-updates] group beside its [catalog]: the plugin of
# Atoll's system updates, with state= as the state file of atoll-updates, and
# helpers which take a second to work and leave looked= and installed= in it.
setup_atoll_updates () {
	local flow=$1 dir=$2 helper
	mkdir -p "$dir"
	atoll_key "$flow" state >"$dir/state.json"
	atoll_key "$flow" state | sed 's/}$/, "looking": "BOOT"}/' |
		sed "s/BOOT/$(cat /proc/sys/kernel/random/boot_id)/" >"$dir/look.during"
	atoll_key "$flow" state | sed 's/}$/, "installing": true}/' >"$dir/install.during"
	sed -n '/^\[atoll-updates\]/,/^\[/p' "$flow" | sed -n 's/^looked=//p' >"$dir/look.after"
	sed -n '/^\[atoll-updates\]/,/^\[/p' "$flow" | sed -n 's/^installed=//p' >"$dir/install.after"
	for helper in look install; do
		cat >"$dir/$helper" <<-EOF
		#!/bin/sh
		cd "$dir" || exit 1
		( cp $helper.during new; mv new state.json; sleep 1
		  sed "s/BOOT/\$(cat /proc/sys/kernel/random/boot_id)/g; s/NOW/\$(date +%s.%N)/g" $helper.after >new
		  mv new state.json ) >/dev/null 2>&1 &
		EOF
		chmod +x "$dir/$helper"
	done
	export GS_TEST_ATOLL_UPDATES_DIR=$dir
	GNOME_SOFTWARE_PLUGINS_ALLOWLIST=$GNOME_SOFTWARE_PLUGINS_ALLOWLIST,atoll-updates
}

# Inside the session of one flow: start the app with the flow's catalogue and
# script, wait for it to quit, and keep its trace and stderr.
run_one () {
	local flow=$1 name tmp rc size text_scale
	name=$(basename "$flow" .flow)
	tmp=$(mktemp -d /tmp/gs-flow-XXXXXX)
	export XDG_CONFIG_HOME=$tmp/config XDG_CACHE_HOME=$tmp/cache XDG_DATA_HOME=$tmp/data XDG_STATE_HOME=$tmp/state
	mkdir -p "$XDG_CONFIG_HOME/glib-2.0/settings" "$XDG_DATA_HOME/applications"

	# No automatic downloads, no reviews from the network, no first-run
	# dialog, and no background check for updates unless the flow asks.
	cat >"$XDG_CONFIG_HOME/glib-2.0/settings/keyfile" <<-EOF
	[org/gnome/software]
	download-updates=false
	first-run=false
	review-server=''
	check-timestamp=int64 $(date +%s)
	EOF
	# and the flow's own [settings], such as a packaging-format-preference
	sed -n '/^\[settings\]$/,/^\[/{/^\[/d;/^#/d;/^$/d;p}' "$flow" >>"$XDG_CONFIG_HOME/glib-2.0/settings/keyfile"
	# and the size of the window and the text of its [window]
	size=$(window_key "$flow" size)
	if [ -n "$size" ]; then
		mkdir -p "$XDG_STATE_HOME/gnome-software"
		printf '[WindowState]\nwidth=%s\nheight=%s\nmaximized=false\n' "${size%x*}" "${size#*x}" \
			>"$XDG_STATE_HOME/gnome-software/window-state"
	fi
	text_scale=$(window_key "$flow" text_scale)
	if [ -n "$text_scale" ]; then
		# there is no settings portal here to ask for the scaling factor
		mkdir -p "$XDG_CONFIG_HOME/gtk-4.0"
		printf '[Settings]\ngtk-xft-dpi=%s\n' "$(awk "BEGIN { print int(96 * 1024 * $text_scale) }")" \
			>"$XDG_CONFIG_HOME/gtk-4.0/settings.ini"
	fi
	if [ -n "$(window_key "$flow" locale)" ]; then
		# only the texts: the trace has numbers
		unset LC_ALL
		LANG=C.UTF-8 LC_MESSAGES=$(window_key "$flow" locale)
		export LANG LC_MESSAGES
	fi
	export GSETTINGS_BACKEND=keyfile

	export GS_TEST_APPSTREAM_XML='<?xml version="1.0"?><components version="0.14" origin="flow-tests"/>'
	if grep -q '^\[flatpak\]' "$flow"; then
		setup_flatpak "$flow" "$tmp" >"$log/$name.setup" 2>&1 || {
			echo 125 >"$log/$name.rc"
			rm -rf "$tmp"
			return 0
		}
	else
		# The catalogue is the part of the flow file from [catalog] on;
		# its files, such as screenshots, are named from the flow's
		# directory.
		sed -n '/^\[catalog\]/,$p' "$flow" >"$tmp/catalog.ini"
		export GS_TEST_DUMMY_CATALOG=$tmp/catalog.ini
		GS_TEST_DUMMY_CATALOG_DIR=$(dirname "$(readlink -f "$flow")")
		export GS_TEST_DUMMY_CATALOG_DIR
		export GNOME_SOFTWARE_PLUGINS_ALLOWLIST=appstream,dummy-catalog,generic-updates,hardcoded-blocklist,os-release,provenance,provenance-license
		if grep -q '^\[atoll-updates\]' "$flow"; then
			setup_atoll_updates "$flow" "$tmp/atoll-updates"
		fi
	fi
	export GS_UI_TRACE=$log/$name.jsonl GS_UI_SCRIPT=$flow
	unset GS_TEST_DUMMY_ENABLE G_MESSAGES_DEBUG http_proxy https_proxy HTTP_PROXY HTTPS_PROXY

	timeout -s ABRT "$(awk "BEGIN { print int(120 * ${FLOW_TIME_SCALE:-1}) }")" \
		"${GS_BIN:-gnome-software}" --verbose >"$log/$name.out" 2>"$log/$name.err"
	rc=$?
	echo "$rc" >"$log/$name.rc"
	rm -rf "$tmp"
	return 0
}

if [ -n "${one:-}" ]; then
	run_one "$one"
	exit 0
fi

[ ${#flows[@]} -gt 0 ] || { echo "usage: run.sh [--log DIR] (--all | FLOW...)" >&2; exit 2; }

# Whether a report fails only on the frame budget (I5)
i5_only () {
	[ "$(head -1 "$1")" = FAIL ] && ! tail -n +2 "$1" | grep -v -e '^I5:' -e '^$' -q
}

# Runs the flow $path in a session of its own and checks its trace: sets
# result, rc and secs
run_check () {
	local start replay_opt=
	start=$(date +%s.%N)
	# shellcheck disable=SC2086
	${FLOW_SESSION_WRAPPER:-dbus-run-session --} "$0" --log "$log" --one "$path" >"$log/$name.session" 2>&1
	secs=$(awk "BEGIN { printf \"%.1f\", $(date +%s.%N) - $start }")
	# the store's message log, replayed through the reducer (flow-replay.c)
	if [ -n "${FLOW_REPLAY:-}" ] && [ -x "$FLOW_REPLAY" ]; then
		"$FLOW_REPLAY" "$log/$name.jsonl" >"$log/$name.replay" 2>&1
		replay_opt="--replay $log/$name.replay"
	fi
	# shellcheck disable=SC2086
	result=$(python3 "$here/check.py" --flow "$path" --trace "$log/$name.jsonl" \
		--stderr "$log/$name.err" --rc "$(cat "$log/$name.rc" 2>/dev/null || echo 125)" \
		--report "$log/$name.report" $replay_opt)
	rc=$?
}

fail=0 total_start=$(date +%s.%N)
: >"$log/results.tsv"
for f in "${flows[@]}"; do
	path=$(flow_path "$f")
	if [ -z "$path" ] || [ ! -f "$path" ]; then
		echo "flow: no such flow '$f'"
		fail=1
		continue
	fi
	name=$(basename "$path" .flow)
	run_check
	# A frame over the budget can be a slow moment of the machine, which
	# the flows share with whatever else runs. A flow which fails only on
	# that (I5) runs once more, and is FLAKY if it passes then; a slow frame
	# which the code causes fails both runs. The first run's files are kept
	# as <flow>.try1.*.
	if [ $rc != 0 ] && [ -z "${FLOW_NO_RETRY:-}" ] && i5_only "$log/$name.report"; then
		for ext in setup session jsonl out err rc replay report; do
			[ ! -f "$log/$name.$ext" ] || mv "$log/$name.$ext" "$log/$name.try1.$ext"
		done
		first_secs=$secs
		run_check
		secs=$(awk "BEGIN { printf \"%.1f\", $first_secs + $secs }")
		if [ $rc = 0 ]; then
			result=FLAKY
			sed -n 's/^I5: a frame/I5 (first run): a frame/p' "$log/$name.try1.report" >>"$log/$name.report"
		fi
	fi
	printf 'flow: %-8s %-28s %6ss\n' "$result" "$name" "$secs"
	if [ $rc = 0 ]; then
		grep '^I5' "$log/$name.report" | sed 's/^/flow:   /'
	else
		sed 's/^/flow:   /' "$log/$name.report" | head -40
	fi
	printf 'flow:%s\t%s\t%ss\n' "$name" "$result" "$secs" >>"$log/results.tsv"
	[ $rc = 0 ] || fail=1
done
total=$(awk "BEGIN { printf \"%.1f\", $(date +%s.%N) - $total_start }")
echo "flow: ${#flows[@]} flows in ${total}s, log $log"
exit $fail
