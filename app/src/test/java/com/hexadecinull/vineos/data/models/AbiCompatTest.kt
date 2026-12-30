package com.hexadecinull.vineos.data.models

import com.google.common.truth.Truth.assertThat
import org.junit.Test

class AbiCompatTest {
    private fun image(sizeBytes: Long = 500_000L) = OtaImage(
        filename = "test.img",
        url = "https://example.com/test.img",
        sha256 = "0".repeat(64),
        sizeBytes = sizeBytes,
        version = "20.0",
        romType = "VANILLA",
    )

    private fun rom(vararg abis: String) = ROMImage(
        id = "test-rom",
        displayName = "Test ROM",
        androidVersion = "13",
        apiLevel = 33,
        description = "",
        system = image(),
        vendor = image(),
        systemOtaUrl = "https://example.com/system.json",
        vendorOtaUrl = "https://example.com/vendor.json",
        supportedAbis = abis.toList(),
        has32BitSupport = false,
        releaseDate = "2026-01-01",
    )

    @Test
    fun `arm64 host runs arm64 guest natively`() {
        val mode = AbiCompat.hostCanRun(AbiCompat.ARM64_V8A, listOf(AbiCompat.ARM64_V8A))
        assertThat(mode).isEqualTo(AbiCompat.RunMode.NATIVE)
    }

    @Test
    fun `other guest abis are unavailable`() {
        val host = listOf(AbiCompat.ARM64_V8A)
        assertThat(AbiCompat.hostCanRun(AbiCompat.ARMEABI_V7A, host)).isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
        assertThat(AbiCompat.hostCanRun(AbiCompat.ARMEABI, host)).isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
        assertThat(AbiCompat.hostCanRun(AbiCompat.X86_64, host)).isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
        assertThat(AbiCompat.hostCanRun(AbiCompat.X86, host)).isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
    }

    @Test
    fun `only an arm64 primary host is supported`() {
        assertThat(AbiCompat.hostCanRun(AbiCompat.X86_64, listOf(AbiCompat.X86_64)))
            .isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
        assertThat(AbiCompat.hostCanRun(AbiCompat.ARMEABI_V7A, listOf(AbiCompat.ARMEABI_V7A)))
            .isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
    }

    @Test
    fun `edge cases are unavailable`() {
        assertThat(AbiCompat.hostCanRun("mips", listOf(AbiCompat.ARM64_V8A)))
            .isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
        assertThat(AbiCompat.hostCanRun(AbiCompat.ARM64_V8A, listOf("mips")))
            .isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
        assertThat(AbiCompat.hostCanRun(AbiCompat.ARM64_V8A, emptyList()))
            .isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
    }

    @Test
    fun `only the primary host abi is consulted`() {
        val mode = AbiCompat.hostCanRun(
            AbiCompat.ARM64_V8A,
            listOf(AbiCompat.ARMEABI_V7A, AbiCompat.ARM64_V8A),
        )
        assertThat(mode).isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
    }

    @Test
    fun `romRunMode picks native when arm64 is supported`() {
        val mode = AbiCompat.romRunMode(
            rom(AbiCompat.X86_64, AbiCompat.ARM64_V8A),
            listOf(AbiCompat.ARM64_V8A),
        )
        assertThat(mode).isEqualTo(AbiCompat.RunMode.NATIVE)
    }

    @Test
    fun `romRunMode without arm64 is unavailable`() {
        val mode = AbiCompat.romRunMode(
            rom(AbiCompat.X86_64, AbiCompat.X86),
            listOf(AbiCompat.ARM64_V8A),
        )
        assertThat(mode).isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
    }

    @Test
    fun `romRunMode with no supported abis is unavailable`() {
        val mode = AbiCompat.romRunMode(rom(), listOf(AbiCompat.ARM64_V8A))
        assertThat(mode).isEqualTo(AbiCompat.RunMode.UNAVAILABLE)
    }

    @Test
    fun `ALL_EMULATED_ABIS contains exactly the five known abis`() {
        assertThat(AbiCompat.ALL_EMULATED_ABIS).containsExactly(
            AbiCompat.ARM64_V8A,
            AbiCompat.ARMEABI_V7A,
            AbiCompat.ARMEABI,
            AbiCompat.X86_64,
            AbiCompat.X86,
        )
    }
}
