package com.hexadecinull.vineos.data.models

import java.time.Instant
import java.time.ZoneOffset
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json

@Serializable
data class WaydroidOtaResponse(
    val response: List<WaydroidOtaRelease> = emptyList(),
)

@Serializable
data class WaydroidOtaRelease(
    val datetime: Long = 0,
    val filename: String = "",
    val id: String = "",
    val romtype: String = "",
    val size: Long = 0,
    val url: String = "",
    val version: String = "",
)

/**
 * The two Waydroid OTA channels (system and vendor) are JSON indexes whose
 * latest release points at the image zip. [parseLatest] validates the fields
 * the downloader relies on; [toRom] turns the pair into the single ROM entry
 * the rest of the app uses.
 */
object WaydroidOta {
    const val ROM_ID = "waydroid-ota"

    private val json = Json { ignoreUnknownKeys = true }

    fun parseLatest(body: String): WaydroidOtaRelease {
        val response = json.decodeFromString<WaydroidOtaResponse>(body)
        val latest = response.response.maxByOrNull { it.datetime }
            ?: error("The OTA response has no releases")

        val url = latest.url.trim()
        require(url.startsWith("http://") || url.startsWith("https://")) {
            "The latest OTA release has no image URL"
        }
        require(isSha256(latest.id.trim())) {
            "The latest OTA release has no SHA-256 id"
        }
        require(latest.size > 0) {
            "The latest OTA release has no image size"
        }

        return latest.copy(
            url = url,
            id = latest.id.trim().lowercase(),
            filename = latest.filename.trim().ifBlank {
                url.substringBefore('?').substringAfterLast('/')
            },
            version = latest.version.trim().ifBlank { "unknown" },
            romtype = latest.romtype.trim().ifBlank { "WAYDROID" },
        )
    }

    fun toRom(
        system: WaydroidOtaRelease,
        vendor: WaydroidOtaRelease,
        systemOtaUrl: String,
        vendorOtaUrl: String,
    ): ROMImage {
        val (androidVersion, apiLevel) = androidVersionForLineage(system.version)
        val versionLabel = if (system.version == "unknown") "" else " ${system.version}"
        return ROMImage(
            id = ROM_ID,
            displayName = "Waydroid$versionLabel (${system.romtype})",
            androidVersion = androidVersion,
            apiLevel = apiLevel,
            description = "Waydroid arm64 system and vendor images fetched from the configured OTA channels.",
            system = system.toImage(),
            vendor = vendor.toImage(),
            systemOtaUrl = systemOtaUrl,
            vendorOtaUrl = vendorOtaUrl,
            releaseDate = formatDate(maxOf(system.datetime, vendor.datetime)),
            supportedAbis = listOf(AbiCompat.ARM64_V8A),
            has32BitSupport = false,
        )
    }

    /** LineageOS version -> (Android release, API level). */
    fun androidVersionForLineage(version: String): Pair<String, Int> {
        val major = version.substringBefore('.').toIntOrNull()
        return when (major) {
            23 -> "16" to 36
            22 -> "15" to 35
            21 -> "14" to 34
            20 -> "13" to 33
            19 -> "12" to 32
            18 -> "11" to 30
            else -> "Unknown" to 0
        }
    }

    private fun WaydroidOtaRelease.toImage() = OtaImage(
        filename = filename,
        url = url,
        sha256 = id,
        sizeBytes = size,
        version = version,
        romType = romtype,
        datetime = datetime,
    )

    private fun isSha256(value: String): Boolean =
        value.length == 64 && value.all { it.isDigit() || it.lowercaseChar() in 'a'..'f' }

    private fun formatDate(epochSeconds: Long): String {
        if (epochSeconds <= 0) return "Unknown"
        return Instant.ofEpochSecond(epochSeconds).atZone(ZoneOffset.UTC).toLocalDate().toString()
    }
}
