package com.hexadecinull.vineos.domain

import android.content.Context
import android.content.Intent
import android.os.Build
import android.view.WindowManager
import androidx.core.content.ContextCompat
import com.hexadecinull.vineos.BuildConfig
import com.hexadecinull.vineos.data.models.AbiCompat
import com.hexadecinull.vineos.data.models.GuestResolution
import com.hexadecinull.vineos.data.models.ROMImage
import com.hexadecinull.vineos.data.models.VMInstance
import com.hexadecinull.vineos.data.models.VMStatus
import com.hexadecinull.vineos.data.repository.AppPreferences
import com.hexadecinull.vineos.data.repository.InstanceRepository
import com.hexadecinull.vineos.helper.GuestProtocol
import com.hexadecinull.vineos.helper.HelperClient
import com.hexadecinull.vineos.helper.HelperEvent
import com.hexadecinull.vineos.helper.HelperLauncher
import com.hexadecinull.vineos.helper.HelperState
import com.hexadecinull.vineos.helper.TouchPoint
import com.hexadecinull.vineos.native.VineRuntime
import com.hexadecinull.vineos.service.VineService
import dagger.hilt.android.qualifiers.ApplicationContext
import java.io.File
import java.io.IOException
import java.util.concurrent.ConcurrentHashMap
import javax.inject.Inject
import javax.inject.Singleton
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock

@Singleton
class VineVMManager @Inject constructor(
    @ApplicationContext private val context: Context,
    private val instanceRepo: InstanceRepository,
    private val prefs: AppPreferences,
    private val provisioner: InstanceProvisioner,
) {
    private val scope = CoroutineScope(Dispatchers.IO + SupervisorJob())
    private val statusFlows = ConcurrentHashMap<String, MutableStateFlow<VMStatus>>()
    private val errorFlows = ConcurrentHashMap<String, MutableStateFlow<String?>>()
    private val startLocks = ConcurrentHashMap<String, Mutex>()
    private val persistQueue = Channel<Pair<String, VMStatus>>(Channel.UNLIMITED)
    private var idleJob: Job? = null
    private var serviceCount = 0

    val hostAbis: List<String> = Build.SUPPORTED_ABIS.toList()

    private val helper = HelperClient(scope, requireRoot = false) {
        val debugSocket = if (BuildConfig.DEBUG) File(context.filesDir, "rootless.sock").path else null
        ProcessBuilder(HelperLauncher.rootlessCommand(context.applicationInfo.nativeLibraryDir, provisioner.instancesDir.path, debugSocket))
            .start()
    }

    val helperState: StateFlow<HelperState> = helper.state

    init {
        scope.launch { instanceRepo.resetAllStatuses() }
        scope.launch { for ((id, status) in persistQueue) runCatching { instanceRepo.updateStatus(id, status) } }
        scope.launch { helper.events.collect { onHelperEvent(it) } }
    }

    fun isRomCompatible(rom: ROMImage): Boolean = AbiCompat.romRunMode(rom, hostAbis) != AbiCompat.RunMode.UNAVAILABLE

    fun statusFlow(instanceId: String): StateFlow<VMStatus> = flowFor(instanceId).asStateFlow()

    // Why the last start failed, null while all is well
    fun errorFlow(instanceId: String): StateFlow<String?> = errorFlows.getOrPut(instanceId) { MutableStateFlow(null) }.asStateFlow()

    fun isActive(instanceId: String): Boolean = flowFor(instanceId).value in ACTIVE

    fun vinefbPath(instance: VMInstance): String = File(instance.storagePath, "shared/vinefb").path

    fun startInstance(instance: VMInstance) {
        scope.launch { start(instance) }
    }

    private suspend fun start(instance: VMInstance) = startLocks.getOrPut(instance.id) { Mutex() }.withLock {
        if (isActive(instance.id)) return@withLock
        errorFlows[instance.id]?.value = null
        setStatus(instance.id, VMStatus.BOOTING)

        if (hostAbis.none { it == "arm64-v8a" }) {
            return@withLock fail(instance.id, "The rootless engine needs an arm64 phone")
        }
        val up = helper.connect()
        if (up is HelperState.Failed) return@withLock fail(instance.id, up.reason)

        val (screenW, screenH) = deviceScreenSize()
        val quality = instance.resolution?.let(GuestResolution::fromName) ?: prefs.guestResolution.first()
        val plan = DisplayPlanner.plan(screenW, screenH, prefs.screenFit.first(), quality)
        val reply = helper.request(
            "start",
            instance.id,
            instance.storagePath,
            "ram_mb=${instance.ramMb}",
            "cpu_cores=${instance.cpuCores}",
            "data_size_mb=${instance.storageMb}",
            "width=${plan.width}",
            "height=${plan.height}",
            "dpi=${plan.dpi}",
            "refresh=${instance.refreshHz}",
            "network=${if (prefs.guestNetwork.first()) "nat" else "none"}",
            timeoutMs = 120_000,
        )
        if (!reply.ok) fail(instance.id, reply.payload.ifBlank { "The instance could not be started" })
    }

    fun stopInstance(instance: VMInstance) {
        scope.launch { halt(instance.id, force = false) }
    }

    fun killInstance(instanceId: String) {
        scope.launch { halt(instanceId, force = true) }
    }

    private suspend fun halt(instanceId: String, force: Boolean) {
        if (helper.isReady) helper.request(if (force) "kill" else "stop", instanceId, timeoutMs = 30_000)
        setStatus(instanceId, VMStatus.STOPPED)
    }

    suspend fun deleteInstanceFiles(instance: VMInstance) {
        halt(instance.id, force = true)
        val dir = File(instance.storagePath)
        if (dir.exists()) dir.deleteRecursively()
        statusFlows.remove(instance.id)
        errorFlows.remove(instance.id)
    }

    fun pauseInstance(instanceId: String) {
        scope.launch {
            val r = helper.request("pause", instanceId)
            if (r.ok) setStatus(instanceId, VMStatus.PAUSED)
        }
    }

    fun resumeInstance(instanceId: String) {
        scope.launch {
            val r = helper.request("resume", instanceId)
            if (r.ok) setStatus(instanceId, VMStatus.RUNNING)
        }
    }

    fun sendTouch(instanceId: String, action: Int, actionIndex: Int, points: List<TouchPoint>) {
        helper.send(
            "agent_send",
            instanceId,
            GuestProtocol.touchLine(action, actionIndex, points),
            droppable = action == GuestProtocol.ACTION_MOVE,
        )
    }

    suspend fun pressKey(instanceId: String, keycode: Int) {
        helper.send("agent_send", instanceId, GuestProtocol.keyLine(keycode, true))
        helper.send("agent_send", instanceId, GuestProtocol.keyLine(keycode, false))
    }

    fun sendKey(instanceId: String, keycode: Int, down: Boolean) {
        helper.send("agent_send", instanceId, GuestProtocol.keyLine(keycode, down))
    }

    fun sendText(instanceId: String, text: String) {
        helper.send("agent_send", instanceId, GuestProtocol.textLine(text))
    }

    suspend fun fetchDiagnostics(instanceId: String): String {
        val lastError = errorFlows[instanceId]?.value
        val errorLine = if (lastError.isNullOrBlank()) "" else "Last error: $lastError\n\n"
        if (helper.isReady && isActive(instanceId)) {
            val reply = helper.request("diag", instanceId)
            if (reply.ok) return errorLine + reply.payload
        }
        return errorLine + deviceReport()
    }

    // What this phone offers the engine
    suspend fun deviceReport(): String {
        val sb = StringBuilder()
        sb.append("Host ABIs: ").append(hostAbis.joinToString(", ")).append('\n')
        if (VineRuntime.isLoaded) sb.append(VineRuntime.getRuntimeVersion()).append('\n').append(VineRuntime.probeHost()).append('\n')
        when (val s = helper.state.value) {
            is HelperState.Ready -> sb.append("Runtime helper: running\n")
            is HelperState.Failed -> sb.append("Runtime helper: ").append(s.reason).append('\n')
            else -> sb.append("Runtime helper: not started yet\n")
        }
        return sb.toString()
    }

    private fun onHelperEvent(event: HelperEvent) {
        val f = event.fields
        when (event.name) {
            "state" -> {
                val id = f.getOrNull(0) ?: return
                val status = statusOf(f.getOrNull(1).orEmpty())
                if (status == VMStatus.ERROR) {
                    errorFlows.getOrPut(id) { MutableStateFlow(null) }.value =
                        f.getOrNull(2).orEmpty().ifBlank { "The instance stopped unexpectedly" }
                }
                setStatus(id, status)
            }
            "helper_exit" -> {
                val reason = f.getOrNull(0).orEmpty()
                for ((id, flow) in statusFlows) {
                    if (flow.value in ACTIVE) {
                        errorFlows.getOrPut(id) { MutableStateFlow(null) }.value = reason
                        setStatus(id, VMStatus.ERROR)
                    }
                }
            }
        }
    }

    private fun statusOf(state: String): VMStatus = when (state) {
        "booting" -> VMStatus.BOOTING
        "running" -> VMStatus.RUNNING
        "paused" -> VMStatus.PAUSED
        "error" -> VMStatus.ERROR
        else -> VMStatus.STOPPED
    }

    private fun flowFor(instanceId: String): MutableStateFlow<VMStatus> = statusFlows.getOrPut(instanceId) {
        MutableStateFlow(VMStatus.STOPPED)
    }

    private fun fail(instanceId: String, reason: String) {
        errorFlows.getOrPut(instanceId) { MutableStateFlow(null) }.value = reason
        setStatus(instanceId, VMStatus.ERROR)
    }

    private fun setStatus(instanceId: String, status: VMStatus) {
        val flow = flowFor(instanceId)
        if (flow.value == status) return
        flow.value = status
        persistQueue.trySend(instanceId to status)
        refreshService()
    }

    private fun activeCount(): Int = statusFlows.values.count { it.value in ACTIVE }

    @Synchronized
    private fun refreshService() {
        val now = activeCount()
        if (now == serviceCount) return
        val before = serviceCount
        serviceCount = now
        when {
            now > 0 && before == 0 -> {
                idleJob?.cancel()
                idleJob = null
                val intent = Intent(context, VineService::class.java)
                    .setAction(VineService.ACTION_START)
                    .putExtra(VineService.EXTRA_RUNNING, now)
                runCatching { ContextCompat.startForegroundService(context, intent) }
            }
            now > 0 -> VineService.postCount(context, now)
            else -> {
                context.stopService(Intent(context, VineService::class.java))
                idleJob = scope.launch {
                    delay(IDLE_SHUTDOWN_MS)
                    if (activeCount() == 0) helper.shutdown()
                }
            }
        }
    }

    // Real size of the screen including the system bars, which is what the guest should fill
    private fun deviceScreenSize(): Pair<Int, Int> {
        val wm = context.getSystemService(Context.WINDOW_SERVICE) as WindowManager
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val b = wm.maximumWindowMetrics.bounds
            b.width() to b.height()
        } else {
            val m = android.util.DisplayMetrics()

            @Suppress("DEPRECATION")
            wm.defaultDisplay.getRealMetrics(m)
            m.widthPixels to m.heightPixels
        }
    }

    fun shutdown() {
        scope.launch { helper.shutdown() }
    }

    fun cleanup() {
        scope.cancel()
    }

    companion object {
        private val ACTIVE = setOf(VMStatus.BOOTING, VMStatus.RUNNING, VMStatus.PAUSED)
        private const val IDLE_SHUTDOWN_MS = 60_000L
    }
}
