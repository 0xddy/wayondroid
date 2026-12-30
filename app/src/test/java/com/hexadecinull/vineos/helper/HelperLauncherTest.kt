package com.hexadecinull.vineos.helper

import com.google.common.truth.Truth.assertThat
import org.junit.Test

class HelperLauncherTest {
    @Test
    fun `rootless command runs the helper directly`() {
        val cmd = HelperLauncher.rootlessCommand("/lib", "/base")
        assertThat(cmd).containsExactly("/lib/libvine_helper.so", "--base", "/base").inOrder()
    }

    @Test
    fun `debug socket is passed when present`() {
        val cmd = HelperLauncher.rootlessCommand("/lib", "/base", "/tmp/rootless.sock")
        assertThat(cmd).containsExactly(
            "/lib/libvine_helper.so",
            "--base",
            "/base",
            "--debug-socket",
            "/tmp/rootless.sock",
        ).inOrder()
    }
}
