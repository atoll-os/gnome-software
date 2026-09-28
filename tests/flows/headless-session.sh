#!/bin/bash
# Runs a command in a headless Mutter with a virtual 1920x1080 monitor on a
# Wayland display of its own, then stops Mutter. run.sh --headless runs each
# flow this way, inside its own session bus:
#
#   dbus-run-session -- headless-session.sh COMMAND...
#
# so a flow is isolated from the desktop: no other window hides its window,
# which the compositor would then suspend, stopping its frame clock (the
# flow's waits run on it), and no input reaches it.
set -u
display=gs-flow-$$
mutter --headless --no-x11 --virtual-monitor 1920x1080 --wayland-display "$display" \
	>"${FLOW_MUTTER_LOG:-/dev/null}" 2>&1 &
mutter_pid=$!
for _ in $(seq 100); do
	[ -S "$XDG_RUNTIME_DIR/$display" ] && break
	sleep 0.1
done
if [ ! -S "$XDG_RUNTIME_DIR/$display" ]; then
	echo "headless-session: mutter did not start" >&2
	kill "$mutter_pid" 2>/dev/null
	exit 1
fi
unset DISPLAY
export WAYLAND_DISPLAY=$display GDK_BACKEND=wayland
"$@"
status=$?
kill "$mutter_pid" 2>/dev/null
wait "$mutter_pid" 2>/dev/null
exit $status
