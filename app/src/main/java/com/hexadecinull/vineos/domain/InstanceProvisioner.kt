package com.hexadecinull.vineos.domain

import android.content.Context
import android.os.StatFs
import dagger.hilt.android.qualifiers.ApplicationContext
import java.io.File
import java.io.IOException
import java.util.zip.ZipEntry
import java.util.zip.ZipFile
import javax.inject.Inject
import javax.inject.Singleton
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext

data class ProvisionProgress(val fraction: Float, val step: String)

// Unpacks the Waydroid system and vendor OTA zips into a new instance directory.
@Singleton
class InstanceProvisioner @Inject constructor(@ApplicationContext private val context: Context) {
    val instancesDir: File = File(context.filesDir, "instances").also { it.mkdirs() }

    fun instanceDir(instanceId: String): File = File(instancesDir, instanceId)

    fun freeBytes(): Long = runCatching { StatFs(instancesDir.path).availableBytes }.getOrDefault(0L)

    suspend fun create(
        systemZip: File,
        vendorZip: File,
        instanceId: String,
        onProgress: (ProvisionProgress) -> Unit,
    ): Result<File> = create(systemZip, vendorZip, instanceId, freeBytes(), onProgress)

    internal suspend fun create(
        systemZip: File,
        vendorZip: File,
        instanceId: String,
        freeBytes: Long,
        onProgress: (ProvisionProgress) -> Unit,
    ): Result<File> = withContext(Dispatchers.IO) {
        val dir = instanceDir(instanceId)
        try {
            ZipFile(systemZip).use { sysZip ->
                ZipFile(vendorZip).use { venZip ->
                    val systemEntry = findEntry(sysZip, "system.img")
                        ?: throw IOException("The system OTA zip has no system.img")
                    val vendorEntry = findEntry(venZip, "vendor.img")
                        ?: throw IOException("The vendor OTA zip has no vendor.img")
                    if (systemEntry.size <= 0) throw IOException("The system OTA zip has an empty system.img")
                    if (vendorEntry.size <= 0) throw IOException("The vendor OTA zip has an empty vendor.img")

                    val total = systemEntry.size + vendorEntry.size
                    if (freeBytes < total + SAFETY_BYTES) {
                        throw IOException("Not enough free storage. The ROM needs ${total / MB} MB and only ${freeBytes / MB} MB are free.")
                    }
                    if (dir.exists()) throw IOException("The instance folder already exists")
                    if (!dir.mkdirs()) throw IOException("Could not create the instance folder")

                    var done = 0L
                    done = unpack(sysZip, systemEntry, File(dir, "system.img"), done, total, onProgress)
                    done = unpack(venZip, vendorEntry, File(dir, "vendor.img"), done, total, onProgress)
                    Result.success(dir)
                }
            }
        } catch (e: Exception) {
            dir.deleteRecursively()
            if (e is kotlinx.coroutines.CancellationException) throw e
            Result.failure(e)
        }
    }

    private suspend fun unpack(
        zip: ZipFile,
        entry: ZipEntry,
        target: File,
        start: Long,
        total: Long,
        onProgress: (ProvisionProgress) -> Unit,
    ): Long {
        val tmp = File(target.parentFile, "${target.name}.part")
        var done = start
        var lastReport = start
        try {
            zip.getInputStream(entry).use { input ->
                tmp.outputStream().buffered(BUFFER).use { out ->
                    val buf = ByteArray(BUFFER)
                    while (true) {
                        val n = input.read(buf)
                        if (n < 0) break
                        out.write(buf, 0, n)
                        done += n
                        if (done - lastReport >= REPORT_STEP || done == total) {
                            lastReport = done
                            onProgress(
                                ProvisionProgress(
                                    if (total > 0) done.toFloat() / total else 1f,
                                    "Unpacking ${target.name}",
                                ),
                            )
                        }
                        currentCoroutineContext().ensureActive()
                    }
                }
            }
            if (done - start != entry.size) throw IOException("${target.name} is incomplete")
            if (!tmp.renameTo(target)) throw IOException("Could not finish writing ${target.name}")
            return done
        } catch (e: Exception) {
            tmp.delete()
            throw e
        }
    }

    private fun findEntry(zip: ZipFile, name: String): ZipEntry? =
        zip.getEntry(name)
            ?: zip.entries().asSequence().firstOrNull { !it.isDirectory && it.name.substringAfterLast('/') == name }

    companion object {
        private const val BUFFER = 256 * 1024
        private const val REPORT_STEP = 4L * 1024 * 1024
        private const val MB = 1024L * 1024L
        private const val SAFETY_BYTES = 256L * MB
    }
}
