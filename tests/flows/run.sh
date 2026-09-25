#!/bin/bash
# Runs flow tests against the INSTALLED gnome-software, which must be built
# with -Dui_trace=true, and checks each trace with check.py. See README.md.
#
# usage: run.sh [--log DIR] (--all | FLOW...)
#   FLOW is a name such as f3-uninstall, or a path to a .flow file.
# env:   GS_BIN                the application (default: gnome-software)
#        FLOW_SESSION_WRAPPER  runs each flow in its own session; it must
#                              provide a session bus and a display
#                              (default: dbus-run-session --, which needs a
#                              display already)
#        FLOW_TIME_SCALE       multiplies the time bounds (default: 1)
#        FLOWS                 comma separated names, instead of arguments
#        FLOW_FRAME_BUDGET_MS  the longest a frame may take (default: 250;
#                              empty to only report the longest)
# exit:  0 all flows passed or failed as expected, 1 otherwise
set -u
here=$(dirname "$(readlink -f "$0")")
log=
flows=()

while [ $# -gt 0 ]; do
	case $1 in
	--log) log=$2; shift 2 ;;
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

flow_path () {
	case $1 in
	*.flow) readlink -f "$1" ;;
	*) ls "$here"/"$1"*.flow 2>/dev/null | head -1 ;;
	esac
}

# Inside the session of one flow: start the app with the flow's catalogue and
# script, wait for it to quit, and keep its trace and stderr.
run_one () {
	local flow=$1 name tmp rc
	name=$(basename "$flow" .flow)
	tmp=$(mktemp -d /tmp/gs-flow-XXXXXX)
	export XDG_CONFIG_HOME=$tmp/config XDG_CACHE_HOME=$tmp/cache XDG_DATA_HOME=$tmp/data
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
	export GSETTINGS_BACKEND=keyfile

	# The catalogue is the part of the flow file from [catalog] on.
	sed -n '/^\[catalog\]/,$p' "$flow" >"$tmp/catalog.ini"
	export GS_TEST_DUMMY_CATALOG=$tmp/catalog.ini
	export GS_TEST_APPSTREAM_XML='<?xml version="1.0"?><components version="0.14" origin="flow-tests"/>'
	export GNOME_SOFTWARE_PLUGINS_ALLOWLIST=appstream,dummy-catalog,generic-updates,hardcoded-blocklist,os-release,provenance,provenance-license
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
	start=$(date +%s.%N)
	# shellcheck disable=SC2086
	${FLOW_SESSION_WRAPPER:-dbus-run-session --} "$0" --log "$log" --one "$path" >"$log/$name.session" 2>&1
	secs=$(awk "BEGIN { printf \"%.1f\", $(date +%s.%N) - $start }")
	result=$(python3 "$here/check.py" --flow "$path" --trace "$log/$name.jsonl" \
		--stderr "$log/$name.err" --rc "$(cat "$log/$name.rc" 2>/dev/null || echo 125)" \
		--report "$log/$name.report")
	rc=$?
	printf 'flow: %-8s %-28s %6ss\n' "$result" "$name" "$secs"
	if [ $rc = 0 ]; then
		grep '^I5:' "$log/$name.report" | sed 's/^/flow:   /'
	else
		sed 's/^/flow:   /' "$log/$name.report" | head -40
	fi
	printf 'flow:%s\t%s\t%ss\n' "$name" "$result" "$secs" >>"$log/results.tsv"
	[ $rc = 0 ] || fail=1
done
total=$(awk "BEGIN { printf \"%.1f\", $(date +%s.%N) - $total_start }")
echo "flow: ${#flows[@]} flows in ${total}s, log $log"
exit $fail
