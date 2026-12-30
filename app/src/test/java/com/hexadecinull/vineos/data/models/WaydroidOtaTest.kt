package com.hexadecinull.vineos.data.models

import com.google.common.truth.Truth.assertThat
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import org.junit.Test

class WaydroidOtaTest {
    private fun release(
        datetime: Long = 1_790_490_369,
        filename: String = "lineage-20.0-system.zip",
        id: String = "a".repeat(64),
        romtype: String = "VANILLA",
        size: Long = 733_009_660,
        url: String = "https://example.com/system.zip",
        version: String = "20.0",
    ) = WaydroidOtaRelease(
        datetime = datetime,
        filename = filename,
        id = id,
        romtype = romtype,
        size = size,
        url = url,
        version = version,
    )

    @Test
    fun `parseLatest picks the newest release`() {
        val body = """
            {
              "response": [
                {"datetime": 200, "filename": "new.zip", "id": "${"b".repeat(64)}", "romtype": "VANILLA", "size": 20, "url": "https://example.com/new.zip", "version": "20.0"},
                {"datetime": 100, "filename": "old.zip", "id": "${"a".repeat(64)}", "romtype": "VANILLA", "size": 10, "url": "https://example.com/old.zip", "version": "19.1"}
              ]
            }
        """.trimIndent()

        val latest = WaydroidOta.parseLatest(body)
        assertThat(latest.filename).isEqualTo("new.zip")
        assertThat(latest.version).isEqualTo("20.0")
    }

    @Test
    fun `parseLatest ignores unknown fields and fills missing labels`() {
        val body = """
            {
              "extra": true,
              "response": [
                {"datetime": 200, "id": "${"B".repeat(64)}", "size": 20, "url": "https://example.com/system.zip?mirror=1", "unknown": 1}
              ]
            }
        """.trimIndent()

        val latest = WaydroidOta.parseLatest(body)
        assertThat(latest.filename).isEqualTo("system.zip")
        assertThat(latest.version).isEqualTo("unknown")
        assertThat(latest.romtype).isEqualTo("WAYDROID")
        assertThat(latest.id).isEqualTo("b".repeat(64))
    }

    @Test
    fun `parseLatest rejects an empty response`() {
        val result = runCatching { WaydroidOta.parseLatest("""{"response":[]}""") }
        assertThat(result.isFailure).isTrue()
        assertThat(result.exceptionOrNull()?.message).contains("no releases")
    }

    @Test
    fun `parseLatest rejects a missing image URL`() {
        val result = runCatching {
            WaydroidOta.parseLatest("""{"response":[{"datetime":1,"id":"${"a".repeat(64)}","size":1,"url":""}]}""")
        }
        assertThat(result.isFailure).isTrue()
    }

    @Test
    fun `parseLatest rejects an invalid SHA-256`() {
        val result = runCatching {
            WaydroidOta.parseLatest("""{"response":[{"datetime":1,"id":"abc","size":1,"url":"https://example.com/a.zip"}]}""")
        }
        assertThat(result.isFailure).isTrue()
    }

    @Test
    fun `parseLatest rejects a missing size`() {
        val result = runCatching {
            WaydroidOta.parseLatest("""{"response":[{"datetime":1,"id":"${"a".repeat(64)}","size":0,"url":"https://example.com/a.zip"}]}""")
        }
        assertThat(result.isFailure).isTrue()
    }

    @Test
    fun `toRom maps LineageOS to Android version and combines image sizes`() {
        val rom = WaydroidOta.toRom(
            system = release(),
            vendor = release(filename = "vendor.zip", id = "c".repeat(64), size = 77_349_641, url = "https://example.com/vendor.zip", romtype = "MAINLINE"),
            systemOtaUrl = "https://example.com/system.json",
            vendorOtaUrl = "https://example.com/vendor.json",
        )

        assertThat(rom.displayName).isEqualTo("Waydroid 20.0 (VANILLA)")
        assertThat(rom.androidVersion).isEqualTo("13")
        assertThat(rom.apiLevel).isEqualTo(33)
        assertThat(rom.sizeBytes).isEqualTo(733_009_660L + 77_349_641L)
        assertThat(rom.supportedAbis).containsExactly(AbiCompat.ARM64_V8A)
        assertThat(rom.has32BitSupport).isFalse()
        assertThat(rom.system.sha256).isEqualTo("a".repeat(64))
        assertThat(rom.vendor.romType).isEqualTo("MAINLINE")
        assertThat(rom.releaseDate).matches("\\d{4}-\\d{2}-\\d{2}")
    }

    @Test
    fun `androidVersionForLineage covers known and unknown versions`() {
        assertThat(WaydroidOta.androidVersionForLineage("23.0")).isEqualTo("16" to 36)
        assertThat(WaydroidOta.androidVersionForLineage("20.0")).isEqualTo("13" to 33)
        assertThat(WaydroidOta.androidVersionForLineage("18.1")).isEqualTo("11" to 30)
        assertThat(WaydroidOta.androidVersionForLineage("99.0")).isEqualTo("Unknown" to 0)
    }

    @Test
    fun `ROMImage survives a JSON round trip for the on-disk cache`() {
        val json = Json { ignoreUnknownKeys = true }
        val rom = WaydroidOta.toRom(
            system = release(),
            vendor = release(filename = "vendor.zip", id = "c".repeat(64), size = 77_349_641, url = "https://example.com/vendor.zip", romtype = "MAINLINE"),
            systemOtaUrl = "https://example.com/system.json",
            vendorOtaUrl = "https://example.com/vendor.json",
        )

        val decoded = json.decodeFromString<ROMImage>(json.encodeToString(rom))
        assertThat(decoded).isEqualTo(rom)
    }
}
