package me.phie.tawc.install

import android.os.SystemClock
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

    /**
     * [proc] is null for a bus adopted from a previous app process.
     * [leaderStart] (the session leader's start time) tells it apart from
     * a later process that reused its pid.
     */
    private class Bus(val proc: Process?, val sid: Int, val leaderStart: Long) {
        /** The daemon still runs. */
        fun alive(): Boolean = proc?.isAlive ?: (startTime(sid) == leaderStart)

        /** The leader's pid now belongs to someone else. Linux never reuses
         *  an id a live process has as its session, so until then every
         *  process in [sid] is the bus's. */
        fun stale(): Boolean = startTime(sid).let { it >= 0 && it != leaderStart }
    }

    private val buses = HashMap<String, Bus>()
    /** rootfs -> when (elapsedRealtime) its bus last could not start. */
    private val unavailable = HashMap<String, Long>()

    /**
     * Prints `none` without dbus-daemon, `running <pid>` if a bus (say
     * from a previous app process) already answers (no pid if it won't
     * say), else its pid then, once listening, the address. dbus-daemon
     * replaces a stale socket file. Only the address reaches our pipe:
     * activated services inherit /dev/null, so they never depend on this
     * app process reading it (an adopted bus has no reader).
     */
    private val SCRIPT = """
        command -v dbus-daemon >/dev/null 2>&1 || { echo none; exit 0; }
        if command -v dbus-send >/dev/null 2>&1; then
            set -- --bus=$ADDRESS --reply-timeout=1000 --print-reply \
                --dest=org.freedesktop.DBus /org/freedesktop/DBus
            if reply=$(dbus-send "$@" org.freedesktop.DBus.GetConnectionUnixProcessID \
                    string:org.freedesktop.DBus 2>/dev/null) ||
                dbus-send "$@" org.freedesktop.DBus.Peer.Ping >/dev/null 2>&1; then
                echo "running ${'$'}{reply##*uint32 }"; exit 0
            fi
        fi
        echo $$
        exec dbus-daemon --session --address=$ADDRESS --nofork --nopidfile \
            --print-address=3 3>&1 >/dev/null 2>/dev/null </dev/null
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
            if (bus.alive()) return
            buses.remove(rootfs)
        }
        val since = unavailable[rootfs]
        if (since != null && SystemClock.elapsedRealtime() - since < UNAVAILABLE_RETRY_MS) return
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
        // nothing.
        thread(name = "tawc-session-bus", isDaemon = true) {
            try {
                proc.inputStream.bufferedReader().forEachLine { raw ->
                    val line = raw.trim()
                    synchronized(st) {
                        if (st.result != null) return@synchronized
                        when {
                            line == "none" -> st.result = line
                            line == "running" || line.startsWith("running ") -> {
                                st.pid = line.removePrefix("running").trim().toIntOrNull() ?: -1
                                st.result = "running"
                            }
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
        if (result == "ready" || result == "running") {
            // A bus that already answers (left by a previous app process)
            // is adopted too, so the stray watch skips it and stopIfIdle
            // stops it.
            val sid = sessionId(pid)
            val leaderStart = startTime(sid)
            // Never adopt the app's own session: stopIfIdle kills by it.
            if (sid > 0 && leaderStart >= 0 && sid != sessionId(android.os.Process.myPid())) {
                buses[rootfs] = Bus(proc.takeIf { result == "ready" }, sid, leaderStart)
                return
            }
        }
        // Failures back off like a missing dbus-daemon, so a bus that
        // can't start doesn't stall every spawn for READY_TIMEOUT_MS.
        when (result) {
            "none" -> unavailable[rootfs] = SystemClock.elapsedRealtime()
            null -> {
                Log.w(TAG, "session bus: did not come up")
                proc.destroy()
                unavailable[rootfs] = SystemClock.elapsedRealtime()
            }
            "ready" -> {
                Log.w(TAG, "session bus: can't track its session")
                proc.destroy()
                unavailable[rootfs] = SystemClock.elapsedRealtime()
            }
        }
    }

    /** True if [pid] belongs to a bus this process started or adopted. */
    @Synchronized
    fun owns(pid: Int): Boolean {
        buses.values.removeAll { it.stale() }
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
        buses.values.removeAll { it.stale() }
        val sids = buses.values.map { it.sid }.toSet()
        for (pid in File("/proc").list().orEmpty().mapNotNull { it.toIntOrNull() }) {
            if (sessionId(pid) in sids) {
                try { Os.kill(pid, OsConstants.SIGKILL) } catch (_: Exception) {}
            }
        }
        for ((rootfs, bus) in buses) {
            bus.proc?.destroy()
            // Else GDBus would still find $XDG_RUNTIME_DIR/bus with the
            // setting off, and fail instead of starting its own.
            File(rootfs, "tmp/bus").delete()
        }
        buses.clear()
    }

    /** Field 6 of `/proc/<pid>/stat`, or -1. */
    private fun sessionId(pid: Int): Int = statField(pid, 6)?.toIntOrNull() ?: -1

    /** Field 22 of `/proc/<pid>/stat` (start time), or -1. */
    private fun startTime(pid: Int): Long = statField(pid, 22)?.toLongOrNull() ?: -1

    /** Field [n] (1-based, past `comm`) of `/proc/<pid>/stat`, or null. */
    private fun statField(pid: Int, n: Int): String? = try {
        if (pid <= 0) {
            null
        } else {
            val stat = File("/proc/$pid/stat").readText()
            stat.substring(stat.lastIndexOf(')') + 2).split(' ')[n - 3]
        }
    } catch (_: Exception) {
        null
    }

    private object NullSink : java.io.OutputStream() {
        override fun write(b: Int) {}
        override fun write(b: ByteArray, off: Int, len: Int) {}
    }
}
