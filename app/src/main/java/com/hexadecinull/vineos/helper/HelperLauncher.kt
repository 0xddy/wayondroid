package com.hexadecinull.vineos.helper

// Command line that starts libvine_helper.so as the app (no root).
object HelperLauncher {
    const val HELPER_LIB = "libvine_helper.so"

    // debugSocket: debug builds only, lets `adb shell run-as` drive the engine (libvine_helper.so --send SOCKET CMD ARGS...)
    fun rootlessCommand(nativeLibDir: String, baseDir: String, debugSocket: String? = null): List<String> {
        val cmd = mutableListOf("$nativeLibDir/$HELPER_LIB", "--base", baseDir)
        if (debugSocket != null) cmd += listOf("--debug-socket", debugSocket)
        return cmd
    }
}
