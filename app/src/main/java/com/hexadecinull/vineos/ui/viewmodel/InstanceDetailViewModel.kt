package com.hexadecinull.vineos.ui.viewmodel

import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import com.hexadecinull.vineos.data.models.GuestResolution
import com.hexadecinull.vineos.data.models.VMInstance
import com.hexadecinull.vineos.data.models.VMStatus
import com.hexadecinull.vineos.data.repository.AppPreferences
import com.hexadecinull.vineos.data.repository.InstanceRepository
import com.hexadecinull.vineos.domain.VineVMManager
import dagger.hilt.android.lifecycle.HiltViewModel
import javax.inject.Inject
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.combine
import kotlinx.coroutines.flow.stateIn
import kotlinx.coroutines.launch

data class InstanceDetailUiState(val instance: VMInstance? = null, val diagnostics: String = "")

@HiltViewModel
class InstanceDetailViewModel @Inject constructor(
    private val instanceRepo: InstanceRepository,
    private val vmManager: VineVMManager,
    prefs: AppPreferences,
) : ViewModel() {
    private val instanceIdFlow = MutableStateFlow("")
    private val diagnosticsFlow = MutableStateFlow("")

    // No grace period on uiState: sources are already-cached hot flows, so a rebuild on resubscribe is cheap
    val uiState: StateFlow<InstanceDetailUiState> = combine(
        instanceIdFlow,
        instanceRepo.observeAll(),
        diagnosticsFlow,
    ) { id, all, diagnostics ->
        InstanceDetailUiState(instance = all.find { it.id == id }, diagnostics = diagnostics)
    }.stateIn(viewModelScope, SharingStarted.WhileSubscribed(), InstanceDetailUiState())

    fun load(id: String) {
        instanceIdFlow.value = id
    }

    // What an instance without its own resolution gets
    val appResolution: StateFlow<GuestResolution> =
        prefs.guestResolution.stateIn(viewModelScope, SharingStarted.Eagerly, GuestResolution.BALANCED)

    fun setRefreshHz(hz: Int) = editInstance { it.copy(refreshHz = hz) }

    fun setResolution(resolution: GuestResolution?) = editInstance { it.copy(resolution = resolution?.name) }

    private fun editInstance(change: (VMInstance) -> VMInstance) {
        viewModelScope.launch {
            val current = instanceRepo.getById(instanceIdFlow.value) ?: return@launch
            instanceRepo.update(change(current))
        }
    }

    fun launch(instance: VMInstance) {
        viewModelScope.launch {
            instanceRepo.updateStatus(instance.id, VMStatus.BOOTING)
            instanceRepo.touchLastUsed(instance.id)
            vmManager.startInstance(instance)
        }
    }

    fun stop(instance: VMInstance) {
        viewModelScope.launch {
            vmManager.stopInstance(instance)
            instanceRepo.updateStatus(instance.id, VMStatus.STOPPED)
        }
    }

    fun delete(instance: VMInstance) {
        viewModelScope.launch {
            if (instance.status != VMStatus.STOPPED) vmManager.killInstance(instance.id)
            vmManager.deleteInstanceFiles(instance)
            instanceRepo.delete(instance)
        }
    }

    fun refreshDiagnostics() {
        val id = instanceIdFlow.value
        viewModelScope.launch { diagnosticsFlow.value = vmManager.fetchDiagnostics(id) }
    }
}
