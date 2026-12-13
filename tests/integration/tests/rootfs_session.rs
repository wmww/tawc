//! The broker's RUNINSIDE path (`rootfs-run.sh`, `adb::rootfs_run`).

use tawc_integration::adb;

/// The caller waits for the guest: late output arrives and the guest's
/// exit status comes back. Toybox `setsid` on Android 11/12 forks and
/// exits 0 at once, which lost both (old spawn shape; the reproducer
/// needs an API 30-32 target).
#[test]
fn test_rootfs_run_waits_for_guest() {
    tawc_integration::helpers::test_init();
    let out = adb::rootfs_run("sleep 1; echo late; exit 7").expect("rootfs_run");
    let stdout = String::from_utf8_lossy(&out.stdout);
    assert!(
        out.status.code() == Some(7) && stdout.contains("late"),
        "expected exit 7 + \"late\", got {:?}\nstdout:\n{stdout}\nstderr:\n{}",
        out.status.code(),
        String::from_utf8_lossy(&out.stderr),
    );
}

/// A RUNINSIDE spawn finds the app-owned session bus (`SessionBus`) at
/// `$DBUS_SESSION_BUS_ADDRESS`. GDBus too, when installed: under tawcroot
/// it sends SCM_CREDENTIALS claiming virtual root, which failed with
/// EPERM before tawcroot rewrote them.
#[test]
fn test_session_bus_answers() {
    tawc_integration::helpers::test_init();
    let out = adb::rootfs_run(
        "command -v dbus-daemon >/dev/null || { echo no-dbus; exit 0; }; \
         dbus-send --session --print-reply --dest=org.freedesktop.DBus \
             /org/freedesktop/DBus org.freedesktop.DBus.GetId || exit 1; \
         if command -v gdbus >/dev/null; then \
             gdbus call --session --dest org.freedesktop.DBus \
                 --object-path /org/freedesktop/DBus \
                 --method org.freedesktop.DBus.GetId || exit 2; \
         fi; echo bus-ok",
    )
    .expect("rootfs_run");
    let stdout = String::from_utf8_lossy(&out.stdout);
    if stdout.contains("no-dbus") {
        eprintln!("skipping: no dbus-daemon in the test rootfs");
        return;
    }
    assert!(
        out.status.success() && stdout.contains("bus-ok"),
        "session bus did not answer (exit {:?})\nstdout:\n{stdout}\nstderr:\n{}",
        out.status.code(),
        String::from_utf8_lossy(&out.stderr),
    );
}
