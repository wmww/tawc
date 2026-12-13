package me.phie.tawc.install

import android.system.Os
import android.system.OsConstants
import android.util.Log
import me.phie.tawc.Settings
import me.phie.tawc.session.SessionHolds
import java.io.File
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import kotlin.concurrent.thread

/**
 * One D-Bus session bus per rootfs, at [ADDRESS] (`$XDG_RUNTIME_DIR/bus`,
 * also exported by [RootfsEnv]). Started on the first user spawn, stopped
 * with everything it activated when the session goes idle
 * ([stopIfIdle], from the session service's stray watch). Firefox's
 * single-instance handoff needs it; see notes/rootfs-sessions.md
 * ("Session bus").
 *
 * The bus runs in its own session (`startInside` setsids), so "part of
 * the bus" is "in the bus's session id": that covers activated services
 * without tracking them.
 */
internal object SessionBus {
    private const val TAG = "tawc"
    const val ADDRESS = "unix:path=/tmp/bus"
    private const val READY_TIMEOUT_MS = 3000L
    private const val UNAVAILABLE_RETRY_MS = 60_000L

    private class Bus(val proc: Process, val sid: Int)

    private val buses = HashMap<String, Bus>()
    /** rootfs -> when it last had no dbus-daemon. */
    private val unavailable = HashMap<String, Long>()

    /**
     * Prints `none` without dbus-daemon, `running` if a bus (say from a
     * previous app process) already answers, else its pid then, once
     * listening, the address. dbus-daemon replaces a stale socket file.
     */
    private val SCRIPT = """
        command -v dbus-daemon >/dev/null 2>&1 || { echo none; exit 0; }
        if command -v dbus-send >/dev/null 2>&1 &&
            dbus-send --bus=$ADDRESS --dest=org.freedesktop.DBus \
                /org/freedesktop/DBus org.freedesktop.DBus.Peer.Ping \
                >/dev/null 2>&1; then
            echo running; exit 0
        fi
        echo $$
        exec dbus-daemon --session --address=$ADDRESS --nofork --nopidfile \
            --print-address=1 2>/dev/null </dev/null
    """.trimIndent()

    /**
     * Make sure [rootfs] has a bus. Blocks until it listens (at most
     * [READY_TIMEOUT_MS]) when it has to start one; call off the main
     * thread. Never throws: a guest without a bus still runs. No-op
     * with [Settings.sessionBus] off.
     */
    @Synchronized
    fun ensure(method: InstallationMethod, rootfs: String) {
        if (!Settings.sessionBus) return
        val bus = buses[rootfs]
        if (bus != null) {
            if (bus.proc.isAlive) return
            buses.remove(rootfs)
        }
        val since = unavailable[rootfs]
        if (since != null && System.currentTimeMillis() - since < UNAVAILABLE_RETRY_MS) return
        unavailable.remove(rootfs)
        try {
            start(method, rootfs)
        } catch (t: Throwable) {
            Log.w(TAG, "session bus: start failed: $t")
        }
    }

    private class Startup {
        var pid = -1
        var result: String? = null  // "ready", "none" or "running"
        val settled = CountDownLatch(1)
    }

    private fun start(method: InstallationMethod, rootfs: String) {
        val proc = method.startInside(rootfs, SCRIPT)
        proc.outputStream.close()
        thread(isDaemon = true) { runCatching { proc.errorStream.copyTo(NullSink) } }
        val st = Startup()
        // Own thread so the timeout holds even if the guest prints
        // nothing. It keeps draining afterwards: activated services
        // inherit the bus's stdout.
        thread(name = "tawc-session-bus", isDaemon = true) {
            try {
                proc.inputStream.bufferedReader().forEachLine { raw ->
                    val line = raw.trim()
                    synchronized(st) {
                        if (st.result != null) return@synchronized
                        when {
                            line == "none" || line == "running" -> st.result = line
                            st.pid < 0 && line.toIntOrNull() != null -> st.pid = line.toInt()
                            st.pid > 0 && line.startsWith("unix:") -> st.result = "ready"
                        }
                        if (st.result != null) st.settled.countDown()
                    }
                }
            } catch (_: Exception) {
            } finally {
                st.settled.countDown()
            }
        }
        st.settled.await(READY_TIMEOUT_MS, TimeUnit.MILLISECONDS)
        val (pid, result) = synchronized(st) { st.pid to st.result }
        if (result == "ready") {
            val sid = sessionId(pid)
            // Never adopt the app's own session: stopIfIdle kills by it.
            if (sid > 0 && sid != sessionId(android.os.Process.myPid())) {
                buses[rootfs] = Bus(proc, sid)
                return
            }
        }
        if (result == "none") unavailable[rootfs] = System.currentTimeMillis()
        // Not ours to keep: an existing bus, no dbus-daemon, or a start
        // that never listened.
        if (result == null || result == "ready") {
            Log.w(TAG, "session bus: did not come up")
            proc.destroy()
        }
    }

    /** True if [pid] belongs to a bus this process started. */
    @Synchronized
    fun owns(pid: Int): Boolean {
        if (buses.isEmpty()) return false
        val sid = sessionId(pid)
        return sid > 0 && buses.values.any { it.sid == sid }
    }

    /**
     * Stop every bus and what it activated, unless something holds the
     * session (a spawn acquires its hold before [ensure], so a bus it
     * just ensured is never torn down under it).
     */
    @Synchronized
    fun stopIfIdle() {
        if (buses.isEmpty() || SessionHolds.reasons.value.isNotEmpty()) return
        val sids = buses.values.map { it.sid }.toSet()
        for (pid in File("/proc").list().orEmpty().mapNotNull { it.toIntOrNull() }) {
            if (sessionId(pid) in sids) {
                try { Os.kill(pid, OsConstants.SIGKILL) } catch (_: Exception) {}
            }
        }
        for (bus in buses.values) bus.proc.destroy()
        buses.clear()
    }

    /** Field 6 of `/proc/<pid>/stat`, or -1. */
    private fun sessionId(pid: Int): Int = try {
        val stat = File("/proc/$pid/stat").readText()
        stat.substring(stat.lastIndexOf(')') + 2).split(' ')[3].toInt()
    } catch (_: Exception) {
        -1
    }

    private object NullSink : java.io.OutputStream() {
        override fun write(b: Int) {}
        override fun write(b: ByteArray, off: Int, len: Int) {}
    }
}
