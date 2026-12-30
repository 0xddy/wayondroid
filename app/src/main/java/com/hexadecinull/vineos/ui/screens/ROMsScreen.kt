package com.hexadecinull.vineos.ui.screens

import android.os.Build
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.Download
import androidx.compose.material.icons.outlined.Storage
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.unit.dp
import com.hexadecinull.vineos.data.models.AbiCompat
import com.hexadecinull.vineos.data.models.DownloadProgress
import com.hexadecinull.vineos.data.models.ROMDownloadState
import com.hexadecinull.vineos.data.models.ROMImage
import com.hexadecinull.vineos.data.repository.AppPreferences

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun ROMsScreen(
    roms: List<ROMImage>,
    downloadProgress: Map<String, DownloadProgress>,
    systemOtaUrl: String,
    vendorOtaUrl: String,
    onSystemOtaUrlChange: (String) -> Unit,
    onVendorOtaUrlChange: (String) -> Unit,
    onFetch: () -> Unit,
    onUseDefaultUrls: () -> Unit,
    onDownloadROM: (ROMImage) -> Unit,
    onROMDetail: (ROMImage) -> Unit,
    isLoading: Boolean,
    error: String?,
    modifier: Modifier = Modifier,
) {
    val hostAbis = remember { Build.SUPPORTED_ABIS.toList() }

    Scaffold(
        topBar = {
            TopAppBar(
                title = { Text("ROMs") },
                colors = TopAppBarDefaults.topAppBarColors(
                    containerColor = MaterialTheme.colorScheme.background,
                )
            )
        },
        modifier = modifier
    ) { innerPadding ->
        LazyColumn(
            modifier = Modifier.fillMaxSize().padding(innerPadding),
            contentPadding = PaddingValues(horizontal = 16.dp, vertical = 8.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp)
        ) {
            item {
                OtaUrlCard(
                    systemOtaUrl = systemOtaUrl,
                    vendorOtaUrl = vendorOtaUrl,
                    onSystemOtaUrlChange = onSystemOtaUrlChange,
                    onVendorOtaUrlChange = onVendorOtaUrlChange,
                    onFetch = onFetch,
                    onUseDefaultUrls = onUseDefaultUrls,
                    isLoading = isLoading,
                    error = error,
                )
            }
            item {
                Text(
                    text = "Available ROM",
                    style = MaterialTheme.typography.titleSmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.padding(top = 4.dp)
                )
            }
            if (roms.isEmpty()) {
                item {
                    if (isLoading) {
                        Row(
                            modifier = Modifier.fillMaxWidth().padding(24.dp),
                            horizontalArrangement = Arrangement.Center,
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                            Spacer(Modifier.width(10.dp))
                            Text("Reading OTA metadata…", color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                    } else {
                        ROMsEmptyState()
                    }
                }
            } else {
                items(roms, key = { it.id }) { rom ->
                    ROMCard(
                        rom = rom,
                        hostAbis = hostAbis,
                        progress = downloadProgress[rom.id],
                        onDownload = { onDownloadROM(rom) },
                        onClick = { onROMDetail(rom) },
                    )
                }
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun OtaUrlCard(
    systemOtaUrl: String,
    vendorOtaUrl: String,
    onSystemOtaUrlChange: (String) -> Unit,
    onVendorOtaUrlChange: (String) -> Unit,
    onFetch: () -> Unit,
    onUseDefaultUrls: () -> Unit,
    isLoading: Boolean,
    error: String?,
) {
    ElevatedCard(shape = RoundedCornerShape(16.dp)) {
        Column(
            modifier = Modifier.padding(16.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Text(
                "Waydroid OTA",
                style = MaterialTheme.typography.titleMedium,
                fontWeight = FontWeight.SemiBold,
            )
            Text(
                "The app reads the latest release from these OTA JSON URLs and downloads both images.",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )

            OutlinedTextField(
                value = systemOtaUrl,
                onValueChange = onSystemOtaUrlChange,
                label = { Text("System OTA URL") },
                singleLine = true,
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Uri),
                modifier = Modifier.fillMaxWidth(),
            )
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                AssistChip(
                    onClick = { onSystemOtaUrlChange(AppPreferences.DEFAULT_SYSTEM_OTA_URL) },
                    label = { Text("VANILLA") },
                )
                AssistChip(
                    onClick = { onSystemOtaUrlChange(AppPreferences.GAPPS_SYSTEM_OTA_URL) },
                    label = { Text("GAPPS") },
                )
            }

            OutlinedTextField(
                value = vendorOtaUrl,
                onValueChange = onVendorOtaUrlChange,
                label = { Text("Vendor OTA URL") },
                singleLine = true,
                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Uri),
                modifier = Modifier.fillMaxWidth(),
            )
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                AssistChip(
                    onClick = { onVendorOtaUrlChange(AppPreferences.DEFAULT_VENDOR_OTA_URL) },
                    label = { Text("MAINLINE") },
                )
            }

            if (error != null) {
                Text(
                    error,
                    color = MaterialTheme.colorScheme.error,
                    style = MaterialTheme.typography.bodySmall,
                )
            }

            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Button(
                    onClick = onFetch,
                    enabled = !isLoading,
                    modifier = Modifier.weight(1f),
                ) {
                    if (isLoading) {
                        CircularProgressIndicator(modifier = Modifier.size(18.dp), strokeWidth = 2.dp)
                        Spacer(Modifier.width(8.dp))
                    }
                    Text(if (isLoading) "Fetching…" else "Fetch latest")
                }
                TextButton(onClick = onUseDefaultUrls) { Text("Defaults") }
            }
        }
    }
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
private fun ROMCard(
    rom: ROMImage,
    hostAbis: List<String>,
    progress: DownloadProgress?,
    onDownload: () -> Unit,
    onClick: () -> Unit,
) {
    val runMode = remember(rom.id, hostAbis) { AbiCompat.romRunMode(rom, hostAbis) }
    val unavailable = runMode == AbiCompat.RunMode.UNAVAILABLE

    ElevatedCard(
        onClick = onClick,
        shape = RoundedCornerShape(16.dp),
        elevation = CardDefaults.elevatedCardElevation(defaultElevation = 2.dp),
        enabled = !unavailable,
    ) {
        Column(modifier = Modifier.padding(16.dp)) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                horizontalArrangement = Arrangement.spacedBy(12.dp)
            ) {
                Surface(
                    color = if (unavailable) {
                        MaterialTheme.colorScheme.surfaceVariant
                    } else {
                        MaterialTheme.colorScheme.primaryContainer
                    },
                    shape = RoundedCornerShape(12.dp),
                    modifier = Modifier.size(52.dp)
                ) {
                    Box(contentAlignment = Alignment.Center) {
                        Text(
                            text = if (rom.apiLevel > 0) rom.apiLevel.toString() else "?",
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.Bold,
                            color = if (unavailable) {
                                MaterialTheme.colorScheme.onSurfaceVariant
                            } else {
                                MaterialTheme.colorScheme.onPrimaryContainer
                            },
                        )
                    }
                }

                Column(modifier = Modifier.weight(1f)) {
                    Text(
                        text = rom.displayName,
                        style = MaterialTheme.typography.titleMedium,
                        color = if (unavailable) {
                            MaterialTheme.colorScheme.onSurface.copy(alpha = 0.4f)
                        } else {
                            MaterialTheme.colorScheme.onSurface
                        },
                    )
                    Text(
                        text = "LineageOS ${rom.system.version} · Android ${rom.androidVersion}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Spacer(Modifier.height(4.dp))
                    Row(horizontalArrangement = Arrangement.spacedBy(6.dp)) {
                        rom.supportedAbis.forEach { abi -> ROMFeatureChip(label = abi) }
                        ROMSizeChip(bytes = rom.sizeBytes)
                        when (runMode) {
                            AbiCompat.RunMode.UNAVAILABLE -> ROMUnavailableChip()
                            else                          -> {}
                        }
                    }
                }

                when {
                    unavailable -> {}
                    rom.isDownloaded -> {
                        FilledTonalIconButton(onClick = {}) {
                            Icon(
                                Icons.Filled.CheckCircle,
                                contentDescription = "Downloaded",
                                tint = MaterialTheme.colorScheme.primary
                            )
                        }
                    }
                    progress?.state == ROMDownloadState.DOWNLOADING -> {}
                    else -> {
                        FilledTonalIconButton(onClick = onDownload) {
                            Icon(Icons.Filled.Download, contentDescription = "Download ${rom.displayName}")
                        }
                    }
                }
            }

            if (progress != null && progress.state == ROMDownloadState.DOWNLOADING) {
                Spacer(Modifier.height(10.dp))
                Column {
                    Row(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.SpaceBetween
                    ) {
                        Text(
                            "Downloading images…",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                        Text(
                            "${progress.progressPercent}%",
                            style = MaterialTheme.typography.labelSmall,
                            color = MaterialTheme.colorScheme.onSurfaceVariant
                        )
                    }
                    Spacer(Modifier.height(4.dp))
                    LinearProgressIndicator(
                        progress = { progress.progressFraction },
                        modifier = Modifier.fillMaxWidth(),
                    )
                }
            }
        }
    }
}

@Composable
private fun ROMFeatureChip(label: String) {
    Surface(
        color = MaterialTheme.colorScheme.secondaryContainer,
        shape = RoundedCornerShape(6.dp)
    ) {
        Text(
            text = label,
            modifier = Modifier.padding(horizontal = 7.dp, vertical = 2.dp),
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSecondaryContainer,
        )
    }
}

@Composable
private fun ROMSizeChip(bytes: Long) {
    val label = when {
        bytes >= 1_073_741_824L -> "%.1f GB".format(bytes / 1_073_741_824.0)
        bytes >= 1_048_576L     -> "%.0f MB".format(bytes / 1_048_576.0)
        else                    -> "$bytes B"
    }
    Surface(
        color = MaterialTheme.colorScheme.surfaceVariant,
        shape = RoundedCornerShape(6.dp)
    ) {
        Text(
            text = label,
            modifier = Modifier.padding(horizontal = 7.dp, vertical = 2.dp),
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}

@Composable
private fun ROMUnavailableChip() {
    Surface(
        color = MaterialTheme.colorScheme.errorContainer,
        shape = RoundedCornerShape(6.dp)
    ) {
        Text(
            text = "Incompatible",
            modifier = Modifier.padding(horizontal = 7.dp, vertical = 2.dp),
            style = MaterialTheme.typography.labelSmall,
            color = MaterialTheme.colorScheme.onErrorContainer,
        )
    }
}

@Composable
private fun ROMsEmptyState(modifier: Modifier = Modifier) {
    Column(
        modifier = modifier.fillMaxWidth().padding(32.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.Center,
    ) {
        Icon(
            Icons.Outlined.Storage,
            contentDescription = null,
            modifier = Modifier.size(80.dp),
            tint = MaterialTheme.colorScheme.primary.copy(alpha = 0.4f)
        )
        Spacer(Modifier.height(20.dp))
        Text(
            "No Waydroid ROM yet",
            style = MaterialTheme.typography.headlineSmall,
            color = MaterialTheme.colorScheme.onSurface,
        )
        Spacer(Modifier.height(8.dp))
        Text(
            "Set the System and Vendor OTA URLs above, then tap Fetch latest.",
            style = MaterialTheme.typography.bodyMedium,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
        )
    }
}
