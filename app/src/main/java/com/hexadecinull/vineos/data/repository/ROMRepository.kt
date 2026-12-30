package com.hexadecinull.vineos.data.repository

import android.content.Context
import android.os.StatFs
import com.hexadecinull.vineos.data.models.DownloadProgress
import com.hexadecinull.vineos.data.models.OtaImage
import com.hexadecinull.vineos.data.models.ROMDownloadState
import com.hexadecinull.vineos.data.models.ROMImage
import com.hexadecinull.vineos.data.models.WaydroidOta
import com.hexadecinull.vineos.data.models.WaydroidOtaRelease
import dagger.hilt.android.qualifiers.ApplicationContext
import java.io.File
import java.io.IOException
import java.security.MessageDigest
import java.util.concurrent.atomic.AtomicLong
import javax.inject.Inject
import javax.inject.Singleton
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.map
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json
import okhttp3.OkHttpClient
import okhttp3.Request

/**
 * Resolves the user's Waydroid System and Vendor OTA JSON URLs to the newest
 * image zips, downloads and verifies both, and exposes the pair as one ROM.
 */
@Singleton
class ROMRepository @Inject constructor(
    @ApplicationContext private val context: Context,
    private val httpClient: OkHttpClient,
    private val prefs: AppPreferences,
) {
    private val romsDir = File(context.filesDir, "roms").also { it.mkdirs() }
    private val romDir = File(romsDir, WaydroidOta.ROM_ID).also { it.mkdirs() }
    private val metadataFile = File(romDir, METADATA_FILE)
    private val markerFile = File(romDir, MARKER_FILE)
    private val json = Json { ignoreUnknownKeys = true }
    private val operationMutex = Mutex()

    private val _rom = MutableStateFlow(loadCachedRom())
    val roms: Flow<List<ROMImage>> = _rom.map { listOfNotNull(it) }

    private val _downloadProgress = MutableStateFlow<Map<String, DownloadProgress>>(emptyMap())
    val downloadProgress: Flow<Map<String, DownloadProgress>> = _downloadProgress.asStateFlow()

    init {
        _rom.value = _rom.value?.withDownloadState()
    }

    suspend fun refresh(): Result<ROMImage> = withContext(Dispatchers.IO) {
        operationMutex.withLock {
            runCatching {
                val systemOtaUrl = prefs.waydroidSystemOtaUrl.first().trim()
                val vendorOtaUrl = prefs.waydroidVendorOtaUrl.first().trim()
                if (systemOtaUrl.isBlank()) error("Set a Waydroid system OTA URL first")
                if (vendorOtaUrl.isBlank()) error("Set a Waydroid vendor OTA URL first")

                val (system, vendor) = coroutineScope {
                    val systemDeferred = async { fetchLatest(systemOtaUrl, "system") }
                    val vendorDeferred = async { fetchLatest(vendorOtaUrl, "vendor") }
                    systemDeferred.await() to vendorDeferred.await()
                }
                val rom = WaydroidOta.toRom(system, vendor, systemOtaUrl, vendorOtaUrl)
                val stateful = rom.withDownloadState()
                _rom.value = stateful
                saveMetadata(stateful)
                stateful
            }
        }
    }

    suspend fun download(rom: ROMImage, onProgress: (DownloadProgress) -> Unit): Result<File> = withContext(Dispatchers.IO) {
        operationMutex.withLock {
            val total = rom.sizeBytes
            val systemDest = systemFile()
            val vendorDest = vendorFile()
            val systemPart = File(romDir, "$SYSTEM_FILE.part")
            val vendorPart = File(romDir, "$VENDOR_FILE.part")
            runCatching {
                if (rom.id != WaydroidOta.ROM_ID) error("Unknown ROM")
                val free = StatFs(romDir.path).availableBytes
                if (free > 0 && free < total + MIN_FREE_BYTES) {
                    val existing = listOf(systemDest, vendorDest).sumOf { if (it.isFile) it.length() else 0L }
                    if (free + existing < total + MIN_FREE_BYTES) {
                        error("Not enough free storage. This ROM needs ${total / MB} MB and ${free / MB} MB are free.")
                    }
                    // Replacing old images: free their space before downloading.
                    systemDest.delete()
                    vendorDest.delete()
                    markerFile.delete()
                }

                updateProgress(rom.id, 0L, total, ROMDownloadState.DOWNLOADING)
                val systemBytes = AtomicLong(0)
                val vendorBytes = AtomicLong(0)
                val progressLock = Any()
                fun report() {
                    synchronized(progressLock) {
                        val downloaded = (systemBytes.get() + vendorBytes.get()).coerceIn(0L, total)
                        val progress = DownloadProgress(rom.id, downloaded, total, ROMDownloadState.DOWNLOADING)
                        updateProgress(rom.id, downloaded, total, ROMDownloadState.DOWNLOADING)
                        onProgress(progress)
                    }
                }

                coroutineScope {
                    val systemDeferred = async {
                        downloadOne(rom.system, systemDest) { bytes ->
                            systemBytes.set(bytes)
                            report()
                        }
                    }
                    val vendorDeferred = async {
                        downloadOne(rom.vendor, vendorDest) { bytes ->
                            vendorBytes.set(bytes)
                            report()
                        }
                    }
                    systemDeferred.await()
                    vendorDeferred.await()
                }
                report()

                updateProgress(rom.id, total, total, ROMDownloadState.VERIFYING)
                markerFile.writeText("${rom.system.sha256}\n${rom.vendor.sha256}\n")
                val updated = rom.copy(isDownloaded = true, downloadState = ROMDownloadState.READY)
                _rom.value = updated
                saveMetadata(updated)
                updateProgress(rom.id, total, total, ROMDownloadState.READY)
                romDir
            }.onFailure {
                systemPart.delete()
                vendorPart.delete()
                if (_downloadProgress.value[rom.id]?.state != ROMDownloadState.CORRUPTED) {
                    updateProgress(rom.id, 0L, total, ROMDownloadState.NOT_DOWNLOADED)
                }
                _rom.value = _rom.value?.withDownloadState()
                if (it is CancellationException) throw it
            }
        }
    }

    suspend fun delete(rom: ROMImage) = withContext(Dispatchers.IO) {
        operationMutex.withLock {
            if (rom.id == WaydroidOta.ROM_ID) {
                systemFile().delete()
                vendorFile().delete()
                File(romDir, "$SYSTEM_FILE.part").delete()
                File(romDir, "$VENDOR_FILE.part").delete()
                markerFile.delete()
                val updated = _rom.value?.copy(isDownloaded = false, downloadState = ROMDownloadState.NOT_DOWNLOADED)
                if (updated != null) {
                    _rom.value = updated
                    saveMetadata(updated)
                }
                _downloadProgress.value = _downloadProgress.value - rom.id
            }
        }
    }

    fun getRom(romId: String): ROMImage? = _rom.value?.takeIf { it.id == romId }

    /** The two downloaded OTA zips, ready for the instance provisioner. */
    fun downloadedFiles(romId: String): Pair<File, File>? {
        val rom = _rom.value?.takeIf { it.id == romId && it.isDownloaded } ?: return null
        val system = systemFile()
        val vendor = vendorFile()
        if (!system.isFile || !vendor.isFile) return null
        if (system.length() != rom.system.sizeBytes || vendor.length() != rom.vendor.sizeBytes) return null
        return system to vendor
    }

    private fun fetchLatest(url: String, label: String): WaydroidOtaRelease {
        val body = try {
            val request = Request.Builder().url(url).build()
            httpClient.newCall(request).execute().use { response ->
                if (!response.isSuccessful) error("HTTP ${response.code}")
                response.body.string()
            }
        } catch (e: Exception) {
            throw IOException("Could not read the $label OTA: ${e.message ?: e.javaClass.simpleName}", e)
        }
        return try {
            WaydroidOta.parseLatest(body)
        } catch (e: Exception) {
            throw IOException("Invalid $label OTA JSON: ${e.message ?: e.javaClass.simpleName}", e)
        }
    }

    private suspend fun downloadOne(
        image: OtaImage,
        dest: File,
        onBytes: (Long) -> Unit,
    ): Long {
        val part = File(dest.parentFile, "${dest.name}.part")
        part.delete()
        try {
            val digest = MessageDigest.getInstance("SHA-256")
            val request = Request.Builder().url(image.url).build()
            httpClient.newCall(request).execute().use { response ->
                if (!response.isSuccessful) error("HTTP ${response.code} for ${image.filename}")
                val body = response.body
                var downloaded = 0L
                var lastReportMs = 0L
                part.outputStream().buffered(BUFFER_SIZE).use { out ->
                    body.byteStream().buffered(BUFFER_SIZE).use { input ->
                        val buf = ByteArray(BUFFER_SIZE)
                        while (true) {
                            currentCoroutineContext().ensureActive()
                            val n = input.read(buf)
                            if (n < 0) break
                            out.write(buf, 0, n)
                            digest.update(buf, 0, n)
                            downloaded += n
                            val now = System.currentTimeMillis()
                            if (now - lastReportMs >= PROGRESS_INTERVAL_MS) {
                                lastReportMs = now
                                onBytes(downloaded)
                            }
                        }
                    }
                }
                onBytes(downloaded)
                if (downloaded != image.sizeBytes) {
                    error("${image.filename} was $downloaded bytes, expected ${image.sizeBytes}")
                }
            }
            val actual = digest.digest().joinToString("") { "%02x".format(it) }
            if (!actual.equals(image.sha256, ignoreCase = true)) {
                error("SHA-256 verification failed for ${image.filename}")
            }
            dest.delete()
            if (!part.renameTo(dest)) error("Could not save ${image.filename}")
            return image.sizeBytes
        } catch (e: Exception) {
            part.delete()
            throw e
        }
    }

    private fun ROMImage.withDownloadState(): ROMImage {
        val system = systemFile()
        val vendor = vendorFile()
        val filesPresent = system.isFile || vendor.isFile
        val filesMatch = system.isFile && vendor.isFile &&
            system.length() == this.system.sizeBytes &&
            vendor.length() == this.vendor.sizeBytes
        val marker = if (markerFile.isFile) {
            runCatching { markerFile.readLines() }.getOrDefault(emptyList())
        } else {
            emptyList()
        }
        val markerMatches = marker.size >= 2 &&
            marker[0].equals(this.system.sha256, ignoreCase = true) &&
            marker[1].equals(this.vendor.sha256, ignoreCase = true)
        val ready = filesMatch && markerMatches
        return copy(
            isDownloaded = ready,
            downloadState = when {
                ready -> ROMDownloadState.READY
                filesPresent -> ROMDownloadState.CORRUPTED
                else -> ROMDownloadState.NOT_DOWNLOADED
            },
        )
    }

    private fun loadCachedRom(): ROMImage? {
        if (!metadataFile.isFile) return null
        return runCatching { json.decodeFromString<ROMImage>(metadataFile.readText()) }.getOrNull()
    }

    private fun saveMetadata(rom: ROMImage) {
        runCatching { metadataFile.writeText(json.encodeToString(rom)) }
    }

    private fun systemFile() = File(romDir, SYSTEM_FILE)

    private fun vendorFile() = File(romDir, VENDOR_FILE)

    private fun updateProgress(romId: String, downloaded: Long, total: Long, state: ROMDownloadState) {
        _downloadProgress.value = _downloadProgress.value + (romId to DownloadProgress(romId, downloaded, total, state))
    }

    companion object {
        private const val SYSTEM_FILE = "system.zip"
        private const val VENDOR_FILE = "vendor.zip"
        private const val METADATA_FILE = "rom.json"
        private const val MARKER_FILE = "downloaded.sha256"
        private const val BUFFER_SIZE = 64 * 1024
        private const val PROGRESS_INTERVAL_MS = 250L
        private const val MB = 1024L * 1024L
        private const val MIN_FREE_BYTES = 256L * MB
    }
}
