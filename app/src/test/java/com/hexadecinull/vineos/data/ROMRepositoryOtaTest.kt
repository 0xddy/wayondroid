package com.hexadecinull.vineos.data

import android.content.Context
import com.google.common.truth.Truth.assertThat
import com.hexadecinull.vineos.data.models.ROMDownloadState
import com.hexadecinull.vineos.data.models.WaydroidOta
import com.hexadecinull.vineos.data.repository.AppPreferences
import com.hexadecinull.vineos.data.repository.ROMRepository
import io.mockk.every
import io.mockk.mockk
import java.io.ByteArrayOutputStream
import java.io.File
import java.security.MessageDigest
import java.util.concurrent.CountDownLatch
import java.util.concurrent.TimeUnit
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.flow.flowOf
import kotlinx.coroutines.test.runTest
import okhttp3.MediaType.Companion.toMediaType
import okhttp3.OkHttpClient
import okhttp3.Protocol
import okhttp3.Response
import okhttp3.ResponseBody.Companion.toResponseBody
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class ROMRepositoryOtaTest {
    @get:Rule
    val tmpFolder = TemporaryFolder()

    private fun json(
        filename: String,
        id: String,
        size: Long,
        version: String,
        romtype: String,
    ) = """
        {
          "response": [
            {
              "datetime": 1790490369,
              "filename": "$filename",
              "id": "$id",
              "romtype": "$romtype",
              "size": $size,
              "url": "https://example.com/$filename",
              "version": "$version"
            }
          ]
        }
    """.trimIndent()

    private fun client(
        systemJson: String,
        vendorJson: String,
        files: Map<String, ByteArray> = emptyMap(),
        zipGate: (() -> Unit)? = null,
    ): OkHttpClient =
        OkHttpClient.Builder().addInterceptor { chain ->
            val request = chain.request()
            val path = request.url.encodedPath
            val body = when (path) {
                "/system.json" -> systemJson.toByteArray()
                "/vendor.json" -> vendorJson.toByteArray()
                else -> files[path] ?: error("unexpected URL: ${request.url}")
            }
            if (path in files) zipGate?.invoke()
            Response.Builder()
                .request(request)
                .protocol(Protocol.HTTP_1_1)
                .code(200)
                .message("OK")
                .body(body.toResponseBody("application/octet-stream".toMediaType()))
                .build()
        }.build()

    private fun zipBytes(name: String, content: String): ByteArray {
        val out = ByteArrayOutputStream()
        ZipOutputStream(out).use { zip ->
            zip.putNextEntry(ZipEntry(name))
            zip.write(content.toByteArray())
            zip.closeEntry()
        }
        return out.toByteArray()
    }

    private fun sha256(bytes: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it) }

    private fun context(): Context {
        val context = mockk<Context>()
        every { context.filesDir } returns tmpFolder.root
        return context
    }

    private fun prefs(): AppPreferences {
        val prefs = mockk<AppPreferences>()
        every { prefs.waydroidSystemOtaUrl } returns flowOf("https://example.com/system.json")
        every { prefs.waydroidVendorOtaUrl } returns flowOf("https://example.com/vendor.json")
        return prefs
    }

    @Test
    fun `refresh resolves both OTA JSONs and caches the ROM`() = runTest {
        val repo = ROMRepository(
            context = context(),
            httpClient = client(
                systemJson = json("system-new.zip", "a".repeat(64), 733_009_660, "20.0", "VANILLA"),
                vendorJson = json("vendor-new.zip", "b".repeat(64), 77_349_641, "20.0", "MAINLINE"),
            ),
            prefs = prefs(),
        )

        val result = repo.refresh()

        assertThat(result.isSuccess).isTrue()
        val rom = result.getOrThrow()
        assertThat(rom.id).isEqualTo(WaydroidOta.ROM_ID)
        assertThat(rom.system.filename).isEqualTo("system-new.zip")
        assertThat(rom.vendor.filename).isEqualTo("vendor-new.zip")
        assertThat(rom.sizeBytes).isEqualTo(733_009_660L + 77_349_641L)
        assertThat(rom.isDownloaded).isFalse()
        assertThat(rom.downloadState).isEqualTo(ROMDownloadState.NOT_DOWNLOADED)
        assertThat(repo.getRom(WaydroidOta.ROM_ID)).isEqualTo(rom)

        val cached = File(tmpFolder.root, "roms/waydroid-ota/rom.json")
        assertThat(cached.isFile).isTrue()
        assertThat(cached.readText()).contains("system-new.zip")
    }

    @Test
    fun `refresh reports which OTA JSON was invalid`() = runTest {
        val repo = ROMRepository(
            context = context(),
            httpClient = client(
                systemJson = """{"response":[]}""",
                vendorJson = json("vendor-new.zip", "b".repeat(64), 77_349_641, "20.0", "MAINLINE"),
            ),
            prefs = prefs(),
        )

        val result = repo.refresh()

        assertThat(result.isFailure).isTrue()
        assertThat(result.exceptionOrNull()?.message).contains("system OTA")
        assertThat(repo.getRom(WaydroidOta.ROM_ID)).isNull()
    }

    @Test
    fun `downloaded files are absent before a download`() {
        val repo = ROMRepository(
            context = context(),
            httpClient = client(
                systemJson = json("system-new.zip", "a".repeat(64), 10, "20.0", "VANILLA"),
                vendorJson = json("vendor-new.zip", "b".repeat(64), 5, "20.0", "MAINLINE"),
            ),
            prefs = prefs(),
        )

        assertThat(repo.downloadedFiles(WaydroidOta.ROM_ID)).isNull()
    }

    @Test
    fun `download fetches both zips, verifies their hashes, and exposes them`() = runTest {
        val systemZip = zipBytes("system.img", "system-data")
        val vendorZip = zipBytes("vendor.img", "vendor-data")
        val repo = ROMRepository(
            context = context(),
            httpClient = client(
                systemJson = json("system-new.zip", sha256(systemZip), systemZip.size.toLong(), "20.0", "VANILLA"),
                vendorJson = json("vendor-new.zip", sha256(vendorZip), vendorZip.size.toLong(), "20.0", "MAINLINE"),
                files = mapOf(
                    "/system-new.zip" to systemZip,
                    "/vendor-new.zip" to vendorZip,
                ),
            ),
            prefs = prefs(),
        )
        val rom = repo.refresh().getOrThrow()

        val result = repo.download(rom) {}

        assertThat(result.isSuccess).isTrue()
        val files = repo.downloadedFiles(WaydroidOta.ROM_ID)
        assertThat(files).isNotNull()
        val downloaded = files!!
        assertThat(downloaded.first.readBytes()).isEqualTo(systemZip)
        assertThat(downloaded.second.readBytes()).isEqualTo(vendorZip)
        assertThat(repo.getRom(WaydroidOta.ROM_ID)?.isDownloaded).isTrue()
        assertThat(repo.getRom(WaydroidOta.ROM_ID)?.downloadState).isEqualTo(ROMDownloadState.READY)
    }

    @Test
    fun `download rejects a zip whose hash does not match the OTA JSON`() = runTest {
        val systemZip = zipBytes("system.img", "system-data")
        val vendorZip = zipBytes("vendor.img", "vendor-data")
        val repo = ROMRepository(
            context = context(),
            httpClient = client(
                systemJson = json("system-new.zip", "0".repeat(64), systemZip.size.toLong(), "20.0", "VANILLA"),
                vendorJson = json("vendor-new.zip", sha256(vendorZip), vendorZip.size.toLong(), "20.0", "MAINLINE"),
                files = mapOf(
                    "/system-new.zip" to systemZip,
                    "/vendor-new.zip" to vendorZip,
                ),
            ),
            prefs = prefs(),
        )
        val rom = repo.refresh().getOrThrow()

        val result = repo.download(rom) {}

        assertThat(result.isFailure).isTrue()
        assertThat(result.exceptionOrNull()?.message).contains("SHA-256 verification failed")
        assertThat(repo.downloadedFiles(WaydroidOta.ROM_ID)).isNull()
        assertThat(repo.getRom(WaydroidOta.ROM_ID)?.isDownloaded).isFalse()
    }

    @Test
    fun `download runs the system and vendor transfers in parallel`() = runTest {
        val systemZip = zipBytes("system.img", "system-data")
        val vendorZip = zipBytes("vendor.img", "vendor-data")
        val bothStarted = CountDownLatch(2)
        val repo = ROMRepository(
            context = context(),
            httpClient = client(
                systemJson = json("system-new.zip", sha256(systemZip), systemZip.size.toLong(), "20.0", "VANILLA"),
                vendorJson = json("vendor-new.zip", sha256(vendorZip), vendorZip.size.toLong(), "20.0", "MAINLINE"),
                files = mapOf(
                    "/system-new.zip" to systemZip,
                    "/vendor-new.zip" to vendorZip,
                ),
                zipGate = {
                    bothStarted.countDown()
                    if (!bothStarted.await(5, TimeUnit.SECONDS)) {
                        error("system and vendor downloads did not run in parallel")
                    }
                },
            ),
            prefs = prefs(),
        )
        val rom = repo.refresh().getOrThrow()

        val result = repo.download(rom) {}

        assertThat(result.isSuccess).isTrue()
        assertThat(bothStarted.count).isEqualTo(0L)
    }
}
