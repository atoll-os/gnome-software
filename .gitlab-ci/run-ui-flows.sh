#!/bin/bash
# Runs flow tests (tests/flows) in CI against the build in _build, which
# must have been set up with -Dui_trace=true. Installs it, starts a system
# bus, and runs each flow in its own session with a headless mutter.
#
# usage: run-ui-flows.sh [--core | FLOW...]
#   --core  F1, F3, F7, F8 and F9, the five flows which cover all the
#           bugs the harness was written for (the others run locally)
# The logs go to _build/flows; time bounds are scaled for shared runners.
set -u
here=$(dirname "$(readlink -f "$0")")
cd "$here/.." || exit 1

if [ "${1:-}" = --core ]; then
	set -- f1-open-details f3-uninstall f7-update-all f8-installed-during-update f9-updates-background-check
fi

# The upstream CI image has no compositor. The fork's image built from
# fedora-flows.Dockerfile has one; otherwise install it for this job.
if ! command -v mutter >/dev/null; then
	sudo dnf -y -q --setopt=install_weak_deps=False --disablerepo=updates-testing install mutter \
		>_build/dnf-mutter.log 2>&1 || { tail -20 _build/dnf-mutter.log; exit 1; }
fi

sudo meson install -C _build --no-rebuild >_build/meson-install-flows.log 2>&1 \
	|| { tail -20 _build/meson-install-flows.log; exit 1; }
# .gitlab-ci/run-tests.sh starts the system bus in the same job
if [ ! -S /run/dbus/system_bus_socket ]; then
	sudo mkdir -p /run/dbus
	sudo dbus-daemon --system --fork
fi

mkdir -p _build/flows
env -u G_MESSAGES_DEBUG \
	FLOW_TIME_SCALE=${FLOW_TIME_SCALE:-3} \
	FLOW_REPLAY="$PWD/_build/tests/flows/flow-replay" \
	MUTTER_LOG="$PWD/_build/flows/mutter.log" \
	FLOW_SESSION_WRAPPER="dbus-run-session -- $here/flow-session.sh" \
	tests/flows/run.sh --log _build/flows "$@"
