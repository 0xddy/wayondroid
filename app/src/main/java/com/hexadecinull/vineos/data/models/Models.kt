package com.hexadecinull.vineos.data.models

import androidx.room.ColumnInfo
import androidx.room.Entity
import androidx.room.PrimaryKey
import java.util.UUID
import kotlinx.serialization.Serializable

@Entity(tableName = "vm_instances")
data class VMInstance(
    @PrimaryKey val id: String = UUID.randomUUID().toString(),
    val name: String,
    val romId: String,
    val romVersion: String,
    val storagePath: String,
    val status: VMStatus = VMStatus.STOPPED,
    val createdAt: Long = System.currentTimeMillis(),
    val lastUsedAt: Long = System.currentTimeMillis(),
    val ramMb: Int = 1024,
    val cpuCores: Int = 0,
    val storageMb: Int = 4096,
    val androidVersionDisplay: String,
    val isRooted: Boolean = false,
    val iconEmoji: String = "🟢",
    // The guest's screen: frames per second and a GuestResolution name (null follows the app setting)
    @ColumnInfo(defaultValue = "60") val refreshHz: Int = 60,
    val resolution: String? = null,
)

enum class VMStatus {
    STOPPED,
    BOOTING,
    RUNNING,
    PAUSED,
    ERROR,
}

@Serializable
data class OtaImage(
    val filename: String,
    val url: String,
    val sha256: String,
    val sizeBytes: Long,
    val version: String,
    val romType: String,
    val datetime: Long = 0,
)

@Serializable
data class ROMImage(
    val id: String,
    val displayName: String,
    val androidVersion: String,
    val apiLevel: Int,
    val description: String,
    val system: OtaImage,
    val vendor: OtaImage,
    val systemOtaUrl: String,
    val vendorOtaUrl: String,
    val releaseDate: String,
    val minHostApiLevel: Int = 26,
    val supportedAbis: List<String> = listOf(AbiCompat.ARM64_V8A),
    val has32BitSupport: Boolean = false,
    val isDownloaded: Boolean = false,
    val downloadState: ROMDownloadState = ROMDownloadState.NOT_DOWNLOADED,
) {
    val sizeBytes: Long get() = system.sizeBytes + vendor.sizeBytes
}

enum class ROMDownloadState {
    NOT_DOWNLOADED,
    DOWNLOADING,
    VERIFYING,
    READY,
    CORRUPTED,
}

data class DownloadProgress(val romId: String, val bytesDownloaded: Long, val totalBytes: Long, val state: ROMDownloadState) {
    val progressFraction: Float
        get() = if (totalBytes > 0) bytesDownloaded.toFloat() / totalBytes.toFloat() else 0f
    val progressPercent: Int
        get() = (progressFraction * 100).toInt()
}
