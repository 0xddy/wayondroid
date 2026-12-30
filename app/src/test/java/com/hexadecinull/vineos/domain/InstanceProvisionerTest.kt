package com.hexadecinull.vineos.domain

import android.content.Context
import com.google.common.truth.Truth.assertThat
import io.mockk.every
import io.mockk.mockk
import java.io.File
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream
import kotlinx.coroutines.test.runTest
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class InstanceProvisionerTest {
    @get:Rule
    val tmpFolder = TemporaryFolder()

    private fun context(): Context {
        val context = mockk<Context>()
        every { context.filesDir } returns tmpFolder.root
        return context
    }

    private fun zipWith(name: String, content: String): File {
        val file = tmpFolder.newFile("$name.zip")
        ZipOutputStream(file.outputStream()).use { zip ->
            zip.putNextEntry(ZipEntry(name))
            zip.write(content.toByteArray())
            zip.closeEntry()
        }
        return file
    }

    @Test
    fun `create unpacks system and vendor images into the instance`() = runTest {
        val provisioner = InstanceProvisioner(context())
        val systemZip = zipWith("system.img", "system-data")
        val vendorZip = zipWith("vendor.img", "vendor-data")
        val progress = mutableListOf<ProvisionProgress>()

        val result = provisioner.create(
            systemZip = systemZip,
            vendorZip = vendorZip,
            instanceId = "instance-1",
            freeBytes = 1_000_000_000L,
            onProgress = { progress += it },
        )

        assertThat(result.isSuccess).isTrue()
        val dir = result.getOrThrow()
        assertThat(File(dir, "system.img").readText()).isEqualTo("system-data")
        assertThat(File(dir, "vendor.img").readText()).isEqualTo("vendor-data")
        assertThat(progress.last().fraction).isEqualTo(1f)
    }

    @Test
    fun `create fails when the system zip has no system image`() = runTest {
        val provisioner = InstanceProvisioner(context())
        val systemZip = zipWith("other.img", "not-system")
        val vendorZip = zipWith("vendor.img", "vendor-data")

        val result = provisioner.create(
            systemZip = systemZip,
            vendorZip = vendorZip,
            instanceId = "instance-2",
            freeBytes = 1_000_000_000L,
            onProgress = {},
        )

        assertThat(result.isFailure).isTrue()
        assertThat(result.exceptionOrNull()?.message).contains("no system.img")
        assertThat(provisioner.instanceDir("instance-2").exists()).isFalse()
    }

    @Test
    fun `create refuses an instance when free storage is too low`() = runTest {
        val provisioner = InstanceProvisioner(context())
        val systemZip = zipWith("system.img", "system-data")
        val vendorZip = zipWith("vendor.img", "vendor-data")

        val result = provisioner.create(
            systemZip = systemZip,
            vendorZip = vendorZip,
            instanceId = "instance-3",
            freeBytes = 1L,
            onProgress = {},
        )

        assertThat(result.isFailure).isTrue()
        assertThat(result.exceptionOrNull()?.message).contains("Not enough free storage")
        assertThat(provisioner.instanceDir("instance-3").exists()).isFalse()
    }
}
