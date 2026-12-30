package com.hexadecinull.vineos.ui.viewmodel

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.hexadecinull.vineos.data.models.DownloadProgress
import com.hexadecinull.vineos.data.models.ROMImage
import com.hexadecinull.vineos.data.repository.AppPreferences
import com.hexadecinull.vineos.data.repository.ROMRepository
import dagger.hilt.android.lifecycle.HiltViewModel
import javax.inject.Inject
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.launch

data class ROMsUiState(
    val roms: List<ROMImage> = emptyList(),
    val downloadProgress: Map<String, DownloadProgress> = emptyMap(),
    val isLoading: Boolean = true,
    val error: String? = null,
)

@HiltViewModel
class ROMsViewModel @Inject constructor(
    private val romRepo: ROMRepository,
    private val prefs: AppPreferences,
) : ViewModel() {
    val systemOtaUrl = MutableStateFlow(AppPreferences.DEFAULT_SYSTEM_OTA_URL)
    val vendorOtaUrl = MutableStateFlow(AppPreferences.DEFAULT_VENDOR_OTA_URL)

    private val _loading = MutableStateFlow(true)
    private val _error = MutableStateFlow<String?>(null)
    private var refreshGeneration = 0

    // No grace period on uiState: sources are already-cached hot flows, so a rebuild on resubscribe is cheap
    val uiState: StateFlow<ROMsUiState> = combine(
        romRepo.roms,
        romRepo.downloadProgress,
        _loading,
        _error,
    ) { roms, progress, loading, error ->
        ROMsUiState(roms = roms, downloadProgress = progress, isLoading = loading, error = error)
    }.stateIn(
        scope = viewModelScope,
        started = SharingStarted.WhileSubscribed(),
        initialValue = ROMsUiState(),
    )

    init {
        viewModelScope.launch {
            systemOtaUrl.value = prefs.waydroidSystemOtaUrl.first()
            vendorOtaUrl.value = prefs.waydroidVendorOtaUrl.first()
            refresh()
        }
    }

    fun refresh() {
        val generation = ++refreshGeneration
        viewModelScope.launch {
            _loading.value = true
            _error.value = null
            val result = romRepo.refresh()
            if (generation == refreshGeneration) {
                result.onFailure { e ->
                    _error.value = e.message ?: "Could not read the Waydroid OTA metadata"
                }
                _loading.value = false
            }
        }
    }

    fun saveUrls() {
        viewModelScope.launch {
            val system = systemOtaUrl.value.trim()
            val vendor = vendorOtaUrl.value.trim()
            systemOtaUrl.value = system
            vendorOtaUrl.value = vendor
            prefs.setWaydroidSystemOtaUrl(system)
            prefs.setWaydroidVendorOtaUrl(vendor)
            refresh()
        }
    }

    fun resetUrls() {
        systemOtaUrl.value = AppPreferences.DEFAULT_SYSTEM_OTA_URL
        vendorOtaUrl.value = AppPreferences.DEFAULT_VENDOR_OTA_URL
    }

    fun download(rom: ROMImage) {
        viewModelScope.launch {
            _error.value = null
            romRepo.download(rom, onProgress = {}).onFailure { e ->
                _error.value = e.message ?: "Could not download the ROM"
            }
        }
    }

}
