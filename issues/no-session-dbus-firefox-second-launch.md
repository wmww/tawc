# Firefox second launch: "already running" (session bus)

Reported on a Xiaomi Pad 8 Pro (2026-12-13). Firefox hands a second launch
to the running instance over the D-Bus session bus, and TAWC had none.

Fix built, host tests pass, not yet device-tested: `SessionBus` (app-owned bus
per rootfs, notes/rootfs-sessions.md "Session bus") plus the tawcroot
`SCM_CREDENTIALS` rewrite GDBus needs. Verify with
`rootfs_session::test_session_bus_answers`, the hosted test
`hosted_sendmsg_scm_credentials_use_real_ids`, and two Firefox launches
from the launcher. Also check that the notification still goes away once
everything is closed. Delete this issue once verified.
