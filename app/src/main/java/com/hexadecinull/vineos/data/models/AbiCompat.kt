package com.hexadecinull.vineos.data.models

import android.os.Build

object AbiCompat {
    const val ARM64_V8A = "arm64-v8a"
    const val ARMEABI_V7A = "armeabi-v7a"
    const val ARMEABI = "armeabi"
    const val X86_64 = "x86_64"
    const val X86 = "x86"

    val ALL_EMULATED_ABIS = listOf(ARM64_V8A, ARMEABI_V7A, ARMEABI, X86_64, X86)

    enum class RunMode { NATIVE, UNAVAILABLE }

    // Build.SUPPORTED_ABIS can be null or fail to resolve under the JVM unit test stub, so it's read through this guard instead of inline
    private fun currentHostAbis(): List<String> = try {
        Build.SUPPORTED_ABIS?.toList().orEmpty()
    } catch (_: Throwable) {
        emptyList()
    }

    fun hostCanRun(guestAbi: String, hostAbis: List<String> = currentHostAbis()): RunMode =
        if (hostAbis.firstOrNull() == ARM64_V8A && guestAbi == ARM64_V8A) RunMode.NATIVE else RunMode.UNAVAILABLE

    fun romRunMode(rom: ROMImage, hostAbis: List<String> = currentHostAbis()): RunMode = rom.supportedAbis
        .map { hostCanRun(it, hostAbis) }
        .minByOrNull { it.ordinal }
        ?: RunMode.UNAVAILABLE
}
