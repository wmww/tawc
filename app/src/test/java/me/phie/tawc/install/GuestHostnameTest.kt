package me.phie.tawc.install

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File
import java.nio.file.Files

class GuestHostnameTest {
    @get:Rule val tmp = TemporaryFolder()

    private fun run(root: File, name: String) {
        val p = ProcessBuilder("sh", "-c", GuestHostname.configureScript(root.path, name)).inheritIO().start()
        assertEquals(0, p.waitFor())
    }

    @Test
    fun scriptOnExistingRootfs() {
        val root = tmp.newFolder("r")
        val etc = File(root, "etc").apply { mkdirs() }
        File(etc, "hostname").writeText("alarm\n")
        File(etc, "hosts").writeText("127.0.0.1 localhost\n10.0.0.2 nas\n")
        repeat(2) { run(root, "box-arch") }
        assertEquals("box-arch\n", File(etc, "hostname").readText())
        assertEquals("127.0.0.1 localhost\n10.0.0.2 nas\n127.0.1.1 box-arch\n", File(etc, "hosts").readText())
    }

    @Test
    fun scriptDoesNotFollowSymlinks() {
        val root = tmp.newFolder("r")
        val etc = File(root, "etc").apply { mkdirs() }
        val outside = tmp.newFile("outside").apply { writeText("x") }
        for (f in listOf("hostname", "hosts")) Files.createSymbolicLink(File(etc, f).toPath(), outside.toPath())
        run(root, "box-arch")
        assertEquals("x", outside.readText())
        assertEquals("box-arch\n", File(etc, "hostname").readText())
    }

    @Test
    fun flagDefaultsOffAndRoundTrips() {
        val old = Installation.fromJson("""{"id": "arch", "arch": "arm64-v8a"}""")
        assertFalse(old.hostnameSet)
        assertTrue(Installation.fromJson(old.copy(hostnameSet = true).toJson()).hostnameSet)
    }

    @Test
    fun composes() {
        fun c(device: String?, id: String, model: String? = "LE2115") = GuestHostname.compose(device, model, id)
        assertEquals("oneplus-9-arch", c("OnePlus 9", "arch"))
        assertEquals("sams-phone-debian-sid", c("Sam\u2019s  Phone!", "debian_sid"))
        assertEquals("le2115-arch", c(null, "arch"))
        assertEquals("le2115-arch", c("\u624b\u673a", "arch"))
        assertEquals("android-arch", c("", "arch", model = null))
        val long = c("x".repeat(100), "a".repeat(32))
        assertEquals(63, long.length)
        assertEquals("a".repeat(32), long.takeLast(32))
    }
}
