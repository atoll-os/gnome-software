# The Fedora CI image plus a headless Wayland compositor, for the flow tests
# in tests/flows (see .gitlab-ci/run-ui-flows.sh). Nothing else changes, so
# the build stays identical to the one in the upstream image.
#
# Meant to be built once and pushed to the fork's registry, so that
# run-ui-flows.sh does not install mutter in every job (it does while the
# job uses the upstream image):
#   podman build -t registry.gitlab.gnome.org/user_c1a5830a/gnome-software-next/fedora-flows:v26 \
#       -f .gitlab-ci/fedora-flows.Dockerfile .gitlab-ci
#   podman push registry.gitlab.gnome.org/user_c1a5830a/gnome-software-next/fedora-flows:v26
FROM registry.gitlab.gnome.org/gnome/gnome-software/fedora:v26

USER root
RUN dnf -y --setopt=install_weak_deps=False --disablerepo=updates-testing \
        install mutter \
 && dnf clean all
USER user
