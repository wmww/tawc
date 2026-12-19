package me.phie.tawc.install

import android.content.Context
import android.os.Build
import android.provider.Settings

/**
 * Default hostname of a new rootfs: `<device name>-<install id>`, e.g.
 * `oneplus-9-arch`. Written to `/etc/hostname` once
 * ([Installation.hostnameSet]), then the user's; tawcroot's uname(2) reports whatever the file says
 * (tawcroot/src/uts.c).
 */
internal object GuestHostname {
    /** One DNS label; the kernel's own limit is 64. */
    private const val MAX = 63

    fun default(context: Context, id: String): String {
        val device = Settings.Global.getString(context.contentResolver, Settings.Global.DEVICE_NAME)
        return compose(device, Build.MODEL, id)
    }

    /** [deviceName], or [model] if it has nothing usable (unset, or all
     *  non-ASCII), joined to the install [id]. */
    fun compose(deviceName: String?, model: String?, id: String): String {
        val suffix = slug(id).ifEmpty { "linux" }
        val device = slug(deviceName).ifEmpty { slug(model) }.ifEmpty { "android" }
        return device.take(MAX - 1 - suffix.length).trimEnd('-') + "-" + suffix
    }

    private fun slug(s: String?): String = s.orEmpty().lowercase()
        .replace(Regex("['\u2019]"), "") // "Sam's phone" -> sams-phone
        .replace(Regex("[^a-z0-9]+"), "-")
        .trim('-')

    const val LOCALHOST_LINES = "127.0.0.1 localhost\n::1 localhost\n"

    /** So programs can resolve their own hostname without DNS. */
    fun hostsLine(hostname: String) = "127.0.1.1 $hostname\n"

    /** For `InstallationMethod.runOutside`. [hostname] is from [compose].
     *  Runs on existing rootfses too: never writes through a symlink, and
     *  rerunning adds no second hosts line. */
    fun configureScript(rootfs: String, hostname: String): String = """
        set -eu
        ETC='$rootfs/etc'
        rm -f "${'$'}ETC/hostname"
        echo '$hostname' > "${'$'}ETC/hostname"
        chmod 644 "${'$'}ETC/hostname"
        [ ! -L "${'$'}ETC/hosts" ] || exit 0
        [ -s "${'$'}ETC/hosts" ] || printf '127.0.0.1 localhost\n::1 localhost\n' > "${'$'}ETC/hosts"
        grep -qxF '127.0.1.1 $hostname' "${'$'}ETC/hosts" || echo '127.0.1.1 $hostname' >> "${'$'}ETC/hosts"
        chmod 644 "${'$'}ETC/hosts"
    """.trimIndent() + "\n"
}
