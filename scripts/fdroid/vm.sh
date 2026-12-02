#!/bin/bash
# Manage the rig's host VM (see lib.sh).
#
#   vm.sh up        boot it; first run downloads Debian, provisions it
#                   and runs makebs (an hour or more)
#   vm.sh makebs    rebuild the builder VM from current Debian and
#                   fdroidserver master, as production does weekly
#   vm.sh ssh [cmd] shell (or command) as the fdroid user
#   vm.sh trim      return freed VM disk space to the host
#   vm.sh down      shut it down
#   vm.sh destroy   shut down and delete all rig state
set -euo pipefail
# shellcheck source=lib.sh
source "$(cd "$(dirname "$0")" && pwd)/lib.sh"
# shellcheck source=../lib/deps.sh
source "$FDROID_REPO_DIR/scripts/lib/deps.sh"

STATE="$FDROID_STATE_DIR"

wait_ssh() {
    local i
    for i in $(seq 120); do
        fdroid_vm_ssh true 2>/dev/null && return 0
        fdroid_vm_running || { echo "VM exited; see ${STATE#"$FDROID_REPO_DIR"/}/console.log" >&2; return 1; }
        sleep 5
    done
    echo "VM did not come up on ssh; see ${STATE#"$FDROID_REPO_DIR"/}/console.log" >&2
    return 1
}

fetch_image() {
    local base="$STATE/debian-13-genericcloud-amd64.qcow2" sums want
    [ -f "$base" ] && return 0
    sums="$(dep_retry curl -fsSL "${FDROID_VM_IMAGE_URL%/*}/SHA512SUMS")"
    want="$(awk -v f="${FDROID_VM_IMAGE_URL##*/}" '$2 == f {print $1}' <<<"$sums")"
    [ -n "$want" ] || { echo "no checksum for ${FDROID_VM_IMAGE_URL##*/}" >&2; return 1; }
    echo "==> downloading Debian trixie cloud image"
    dep_retry curl -fsSL -o "$base.part" "$FDROID_VM_IMAGE_URL"
    [ "$(sha512sum "$base.part" | awk '{print $1}')" = "$want" ] \
        || { rm -f "$base.part"; echo "image checksum mismatch" >&2; return 1; }
    mv "$base.part" "$base"
}

boot() {
    local seed_pid port
    for t in qemu-system-x86_64 qemu-img; do
        command -v "$t" >/dev/null || { echo "need $t (pacman -S qemu-system-x86 qemu-img)" >&2; exit 1; }
    done
    mkdir -p "$STATE/ssh" "$STATE/seed"
    [ -f "$STATE/ssh/id_ed25519" ] || ssh-keygen -q -t ed25519 -N '' -C tawc-fdroid-vm -f "$STATE/ssh/id_ed25519"
    fetch_image
    [ -f "$STATE/disk.qcow2" ] || qemu-img create -q -f qcow2 -F qcow2 \
        -b "$STATE/debian-13-genericcloud-amd64.qcow2" "$STATE/disk.qcow2" "$FDROID_VM_DISK"

    # cloud-init seed, fetched over the user-net gateway on first boot.
    cat > "$STATE/seed/user-data" <<EOF
#cloud-config
users:
  - name: fdroid
    shell: /bin/bash
    sudo: ALL=(ALL) NOPASSWD:ALL
    ssh_authorized_keys: [$(cat "$STATE/ssh/id_ed25519.pub")]
EOF
    printf 'instance-id: tawc-fdroid-vm\nlocal-hostname: buildserver\n' > "$STATE/seed/meta-data"
    port=$((FDROID_VM_SSH_PORT + 1))
    python3 -I -m http.server -b 127.0.0.1 -d "$STATE/seed" "$port" >/dev/null 2>&1 &
    seed_pid=$!

    echo "==> booting host VM (${FDROID_VM_CPUS} vCPUs, ${FDROID_VM_MEMORY_MB} MB)"
    qemu-system-x86_64 -machine q35,accel=kvm -cpu host \
        -smp "$FDROID_VM_CPUS" -m "$FDROID_VM_MEMORY_MB" \
        -drive "file=$STATE/disk.qcow2,if=virtio,discard=unmap" \
        -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$FDROID_VM_SSH_PORT-:22" \
        -device virtio-net-pci,netdev=n0 \
        -smbios "type=1,serial=ds=nocloud;s=http://10.0.2.2:$port/" \
        -display none -serial "file:$STATE/console.log" \
        -daemonize -pidfile "$STATE/qemu.pid"
    wait_ssh || { kill "$seed_pid"; exit 1; }
    kill "$seed_pid"
}

provision() {
    fdroid_vm_ssh 'cat > /tmp/provision.sh' < "$FDROID_SCRIPT_DIR/provision.sh"
    fdroid_vm_ssh sudo bash /tmp/provision.sh \
        "$FDROID_BUILDER_CPUS" "$FDROID_BUILDER_MEMORY_MB" "$FDROID_DEBIAN_MIRROR"
}

# Production's makebs.sh: `makebuildserver --clean`. The base box is
# pre-added here only so its download gets retried; makebuildserver
# still verifies it against its pinned checksums.
makebs() {
    provision
    fdroid_vm_ssh 'bash -s' <<'EOF'
set -euo pipefail
cd ~/fdroidserver
box="$(sed -n "s/^BASEBOX_DEFAULT = '\(.*\)'/\1/p" makebuildserver)"
ver="$(sed -n 's/^BASEBOX_VERSION_DEFAULT = "\(.*\)"/\1/p' makebuildserver)"
if ! vagrant box list | grep -q "^$box *(libvirt, $ver)"; then
    for delay in 10 30 90 270 0; do
        vagrant box add "$box" --box-version="$ver" --provider=libvirt && break
        [ "$delay" = 0 ] && exit 1
        sleep "$delay"
    done
fi
ionice -c 3 ./makebuildserver --clean --verbose
EOF
    trim
    date +%s > "$STATE/makebs-done"
}

# Hand freed guest blocks back so disk.qcow2 shrinks (the drive has
# discard=unmap).
trim() { fdroid_vm_ssh sudo fstrim -a >/dev/null || true; }

cmd="${1:-}"; shift || true
case "$cmd" in
    up)
        fdroid_vm_running || boot
        [ -f "$STATE/makebs-done" ] || makebs
        ;;
    makebs)
        fdroid_vm_running || boot
        makebs
        ;;
    trim) trim ;;
    ssh)
        if [ $# = 0 ]; then fdroid_vm_ssh -t; else fdroid_vm_ssh "$@"; fi
        ;;
    down)
        fdroid_vm_running || exit 0
        fdroid_vm_ssh sudo poweroff 2>/dev/null || true
        for _ in $(seq 60); do fdroid_vm_running || exit 0; sleep 2; done
        kill "$(cat "$STATE/qemu.pid")"
        ;;
    destroy)
        "$0" down
        rm -rf "$STATE"
        ;;
    *) sed -n '2,12s/^# \{0,1\}//p' "$0" >&2; exit 2 ;;
esac
