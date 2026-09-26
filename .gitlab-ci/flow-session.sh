#!/bin/bash
# Run inside dbus-run-session: start a headless mutter with software
# rendering, run "$@" as its Wayland client, then stop mutter. The mutter
# log goes to $MUTTER_LOG.
set -u
export XDG_RUNTIME_DIR
XDG_RUNTIME_DIR=$(mktemp -d /tmp/gs-flow-xdg-XXXXXX)
chmod 700 "$XDG_RUNTIME_DIR"

export LIBGL_ALWAYS_SOFTWARE=1 GSK_RENDERER=${GSK_RENDERER:-cairo}
export GDK_DEBUG=no-portals GTK_A11Y=none NO_AT_BRIDGE=1

mutter --headless --wayland --no-x11 --virtual-monitor 1920x1080 \
	>"${MUTTER_LOG:-/dev/null}" 2>&1 &
mutter_pid=$!
for _ in $(seq 100); do
	[ -S "$XDG_RUNTIME_DIR/wayland-0" ] && break
	kill -0 "$mutter_pid" 2>/dev/null || break
	sleep 0.1
done
if [ ! -S "$XDG_RUNTIME_DIR/wayland-0" ]; then
	echo "flow-session: headless mutter did not come up, see ${MUTTER_LOG:-(no log)}" >&2
	exit 125
fi
export WAYLAND_DISPLAY=wayland-0 GDK_BACKEND=wayland

"$@"
rc=$?
kill "$mutter_pid" 2>/dev/null
wait "$mutter_pid" 2>/dev/null
exit $rc
