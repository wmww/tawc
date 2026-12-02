#!/bin/bash
# Runs as root inside the rig's host VM (vm.sh copies it in). Sets the VM
# up as an F-Droid buildserver host the way gitlab.com/fdroid/
# fdroid-bootstrap-buildserver's provision.yml does for production: its
# pinned dependency roles' package lists, user `fdroid`, fdroidserver and
# fdroiddata checkouts in its home, Vagrantfile.yaml and
# fdroiddata/builder/Vagrantfile with the production values. Skipped from
# that playbook: firewall, hardening, mail, cron, transparency log.
#
#   provision.sh <builder-cpus> <builder-memory-mb> <debian-mirror>
#
# Idempotent; re-running refreshes the checkouts and config.
set -euo pipefail
BUILDER_CPUS="$1" BUILDER_MEMORY="$2" DEBIAN_MIRROR="$3"
export DEBIAN_FRONTEND=noninteractive

retry() {
    local delay
    for delay in 10 30 90 270 0; do
        "$@" && return 0
        [ "$delay" = 0 ] && break
        echo "retry: '$*' failed, again in ${delay}s" >&2
        sleep "$delay"
    done
    return 1
}

echo 'Acquire::Retries "20";' > /etc/apt/apt.conf.d/99acquire-retries
cat > /etc/apt/sources.list.d/debian.sources <<EOF
Types: deb
URIs: https://deb.debian.org/debian
Suites: trixie trixie-updates trixie-backports
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.pgp

Types: deb
URIs: https://security.debian.org/debian-security
Suites: trixie-security
Components: main
Signed-By: /usr/share/keyrings/debian-archive-keyring.pgp
EOF
rm -f /etc/apt/sources.list
printf 'Package: androguard\nPin: release a=trixie-backports\nPin-Priority: 500\n' \
    > /etc/apt/preferences.d/fdroidserver-from-backports.pref

retry apt-get update
apt-get -y dist-upgrade
# ansible-debian-install-vagrant-libvirt (qemu-kvm is qemu-system-x86 on
# trixie) and ansible-role-install-fdroidserver-dependencies.
apt-get install -y --no-install-recommends \
    bridge-utils busybox dnsmasq-base ebtables libguestfs-tools \
    libvirt-clients libvirt-daemon libvirt-daemon-system netcat-openbsd \
    nfs-kernel-server qemu-system-x86 vagrant vagrant-libvirt \
    androguard python3-asn1crypto python3-babel python3-biplist \
    python3-defusedxml python3-git python3-libvirt python3-magic \
    python3-oscrypto python3-paramiko python3-pil python3-platformdirs \
    python3-progress python3-pycountry python3-qrcode python3-requests \
    python3-ruamel.yaml python3-setuptools python3-vagrant python3-yaml \
    sdkmanager android-sdk apksigner default-jdk-headless dexdump git-svn \
    rsync subversion git ca-certificates openssl

usermod -a -G libvirt,kvm fdroid
systemctl enable --now libvirtd

as_fdroid() { sudo -u fdroid -H bash -c "$1"; }
H=/home/fdroid
# makebuildserver refuses a home libvirt's qemu user can't traverse;
# production's playbook carries the same workaround.
chmod a+X "$H"
# Appended, as production does: prepended, ~/fdroidserver/locale/
# shadows the `locale` command and breaks vagrant.
sed -i '/fdroidserver/d' "$H/.profile"
echo 'export PATH=$PATH:/home/fdroid/fdroidserver' >> "$H/.profile"

if [ -d "$H/fdroidserver/.git" ]; then
    retry as_fdroid "git -C ~/fdroidserver pull --quiet origin master --ff-only"
else
    retry as_fdroid "rm -rf ~/fdroidserver && git clone --quiet https://gitlab.com/fdroid/fdroidserver.git ~/fdroidserver"
fi
cat > "$H/fdroidserver/buildserver/Vagrantfile.yaml" <<EOF
vm_provider: libvirt
debian_mirror: $DEBIAN_MIRROR
EOF

if [ -d "$H/fdroiddata/.git" ]; then
    retry as_fdroid "git -C ~/fdroiddata fetch --quiet --depth 1 origin master"
    as_fdroid "git -C ~/fdroiddata reset --quiet --hard FETCH_HEAD"
else
    retry as_fdroid "rm -rf ~/fdroiddata && git clone --quiet --depth 1 https://gitlab.com/fdroid/fdroiddata.git ~/fdroiddata"
fi
as_fdroid "mkdir -p ~/fdroiddata/builder"
cat > "$H/fdroiddata/builder/Vagrantfile" <<EOF
Vagrant.configure("2") do |config|
  config.vm.box = "buildserver"
  config.vm.synced_folder ".", "/vagrant", disabled: true

  config.vm.provider :libvirt do |libvirt|
    libvirt.cpus = $BUILDER_CPUS
    libvirt.memory = $BUILDER_MEMORY
  end
end
EOF
chown -R fdroid:fdroid "$H/fdroiddata/builder" "$H/fdroidserver/buildserver/Vagrantfile.yaml"
echo "provisioned: fdroidserver $(git -C "$H/fdroidserver" rev-parse --short HEAD)"
