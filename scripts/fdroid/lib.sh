#!/bin/bash
# Shared config for the F-Droid buildserver rig. Sourced by the other
# scripts in this dir; not useful on its own.
#
# The rig is F-Droid's production build setup, run locally: a Debian
# trixie VM stands in for their buildserver host and runs fdroidserver's
# own `makebuildserver` and `fdroid build --server`, which build inside
# a nested libvirt "builder" VM restored from a clean snapshot per build.
# Settings come from gitlab.com/fdroid/fdroid-bootstrap-buildserver
# (production group vars); see notes/reproducible-builds.md.
#
# All state lives under build/fdroid-vm/ (gitignored). `vm.sh destroy`
# removes it.

FDROID_SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
FDROID_REPO_DIR="$(cd "$FDROID_SCRIPT_DIR/../.." && pwd)"
FDROID_STATE_DIR="$FDROID_REPO_DIR/build/fdroid-vm"

# Host VM. Its vCPUs only need to cover the builder's.
FDROID_VM_CPUS="${FDROID_VM_CPUS:-30}"
FDROID_VM_MEMORY_MB="${FDROID_VM_MEMORY_MB:-40960}"
FDROID_VM_DISK=400G
FDROID_VM_SSH_PORT="${FDROID_VM_SSH_PORT:-2232}"
FDROID_VM_IMAGE_URL=https://cloud.debian.org/images/cloud/trixie/latest/debian-13-genericcloud-amd64.qcow2

# Builder VM. Production uses 30 vCPUs and 65536 MB. The CPU count is
# matched; the memory is not, because a 64 GB guest nested in a laptop
# risks the host. Memory only bounds what fits, it doesn't change output.
FDROID_BUILDER_CPUS=30
FDROID_BUILDER_MEMORY_MB="${FDROID_BUILDER_MEMORY_MB:-32768}"
FDROID_DEBIAN_MIRROR=https://debian.osuosl.org/debian/

_fdroid_ssh_opts=(
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null
    -o LogLevel=ERROR -o ServerAliveInterval=30
)

# Run a command in the host VM as the `fdroid` user (production's
# buildserver user, which owns ~/fdroidserver and ~/fdroiddata).
fdroid_vm_ssh() {
    ssh "${_fdroid_ssh_opts[@]}" -i "$FDROID_STATE_DIR/ssh/id_ed25519" \
        -p "$FDROID_VM_SSH_PORT" fdroid@127.0.0.1 "$@"
}

# For `git push` to the host VM.
fdroid_vm_git_ssh() {
    echo "ssh ${_fdroid_ssh_opts[*]} -i $FDROID_STATE_DIR/ssh/id_ed25519 -p $FDROID_VM_SSH_PORT"
}

fdroid_vm_running() {
    local pid
    pid="$(cat "$FDROID_STATE_DIR/qemu.pid" 2>/dev/null)" || return 1
    kill -0 "$pid" 2>/dev/null
}
