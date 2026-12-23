package de.coffeeroast.app.runtime

import android.util.Log
import de.coffeeroast.app.model.*
import de.coffeeroast.app.network.CoffeeRoastApi
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import okhttp3.Response
import okhttp3.WebSocket
import okhttp3.WebSocketListener


data class ConnectionUiState(
    val baseUrl: String = "", val device: DeviceInfo? = null, val roast: RoastState? = null,
    val history: List<TelemetrySample> = emptyList(), val connected: Boolean = false,
    val logs: List<RoastLogSummary> = emptyList(),
    val connecting: Boolean = false, val stale: Boolean = false, val reconnecting: Boolean = false,
    val error: String? = null
)

internal class ConnectionGenerationGuard {
    private var value = 0L
    @Synchronized fun next(): Long = ++value
    @Synchronized fun current(): Long = value
    @Synchronized fun isCurrent(candidate: Long): Boolean = candidate == value
}

object ConnectionRuntime {
    private const val LOG_TAG = "CoffeeRoastConnect"
    private val mutable = MutableStateFlow(ConnectionUiState())
    val state = mutable.asStateFlow()
    @Volatile private var api: CoffeeRoastApi? = null
    @Volatile private var socket: WebSocket? = null
    private var lastSequence = 0L
    private val generations = ConnectionGenerationGuard()
    private val catchUpMutex = Mutex()
    private val reconnectMutex = Mutex()

    suspend fun connect(
        next: CoffeeRoastApi,
        credentials: DeviceCredentials,
        validatedDevice: DeviceInfo? = null,
    ) {
        val generation = beginConnection(next.baseUrl)
        next.credentials = credentials
        val device = validatedDevice ?: next.device()
        if (!generations.isCurrent(generation)) return
        Log.i(LOG_TAG, "Device validated; checking authentication")
        next.checkAuth()
        Log.i(LOG_TAG, "Authentication valid; loading state")
        val roast = next.state()
        Log.i(LOG_TAG, "Initial state loaded")
        if (!publishConnection(generation, next, device, roast, emptyList())) return
        openSocket(next, device, generation)
    }

    suspend fun loadSupplemental(current: CoffeeRoastApi) {
        val generation = generations.current()
        try {
            val logs = current.logs()
            synchronized(this) {
                if (generations.isCurrent(generation) && api === current) {
                    mutable.value = mutable.value.copy(logs = logs)
                }
            }
        } catch (error: CancellationException) {
            throw error
        } catch (_: Exception) {
            // Historical logs are optional; keep the live connection usable.
        }
        try {
            catchUp(current, generation)
        } catch (error: CancellationException) {
            throw error
        } catch (_: Exception) {
            // Historical telemetry is optional; live WebSocket samples continue.
        }
    }

    fun searching() { mutable.value = ConnectionUiState(connecting = true) }

    suspend fun refresh() {
        val current = api ?: return
        val generation = generations.current()
        val roast = try { current.state() } catch (error: CancellationException) { throw error } catch (error: Exception) {
            synchronized(this) {
                if (generations.isCurrent(generation) && api === current)
                    mutable.value = mutable.value.copy(stale = true, error = "Status veraltet · Verbindung wird geprüft")
            }
            throw error
        }
        if (!publishRefresh(generation, current, roast)) return
        catchUp(current, generation)
    }

    suspend fun reconnect(): Boolean = reconnectMutex.withLock {
        val current = api ?: return@withLock false
        val device = mutable.value.device ?: return@withLock false
        val generation = generations.current()
        mutable.value = mutable.value.copy(stale = true, reconnecting = true,
            error = "Verbindung unterbrochen · Wiederverbindung läuft")
        try {
            val roast = current.state()
            if (!publishRefresh(generation, current, roast)) return@withLock false
            synchronized(this) {
                if (generations.isCurrent(generation) && api === current) {
                    socket?.cancel()
                    openSocket(current, device, generation)
                }
            }
            loadSupplemental(current)
            true
        } catch (error: CancellationException) {
            throw error
        } catch (_: Exception) {
            synchronized(this) {
                if (generations.isCurrent(generation) && api === current)
                    mutable.value = mutable.value.copy(stale = true, reconnecting = false,
                        error = "Status veraltet · erneuter Versuch läuft")
            }
            false
        }
    }

    suspend fun control(action: ControlAction) {
        check(!mutable.value.stale || action == ControlAction.STOP) { "Gerätestatus veraltet" }
        val current = api ?: throw IllegalStateException("Nicht verbunden")
        current.control(action)
        refresh()
    }

    suspend fun maintainLease() { api?.heartbeatLease() }

    @Synchronized fun disconnect() {
        generations.next()
        socket?.cancel(); socket = null; api = null; lastSequence = 0
        mutable.value = ConnectionUiState(baseUrl = mutable.value.baseUrl)
    }

    @Synchronized fun closeTransportPreservingState() {
        generations.next()
        socket?.cancel(); socket = null; api = null; lastSequence = 0
        mutable.value = mutable.value.copy(connected = false, connecting = false)
    }

    fun fail(message: String) { mutable.value = mutable.value.copy(connecting = false, error = message) }
    fun failFor(baseUrl: String, message: String) {
        if (mutable.value.baseUrl == baseUrl) mutable.value = mutable.value.copy(connecting = false, error = message)
    }

    @Synchronized private fun beginConnection(baseUrl: String): Long {
        val generation = generations.next()
        socket?.cancel(); socket = null; api = null; lastSequence = 0L
        mutable.value = ConnectionUiState(baseUrl = baseUrl, connecting = true)
        return generation
    }

    @Synchronized private fun publishConnection(generation: Long, next: CoffeeRoastApi, device: DeviceInfo,
        roast: RoastState, logs: List<RoastLogSummary>): Boolean {
        if (!generations.isCurrent(generation)) return false
        api = next
        mutable.value = ConnectionUiState(baseUrl = next.baseUrl, device = device, roast = roast,
            logs = logs, connected = true)
        return true
    }

    @Synchronized private fun publishRefresh(generation: Long, current: CoffeeRoastApi, roast: RoastState): Boolean {
        if (!generations.isCurrent(generation) || api !== current) return false
        mutable.value = mutable.value.copy(roast = roast, connected = true, connecting = false, stale = false, reconnecting = false, error = null)
        return true
    }

    @Synchronized private fun markSocketFailure(generation: Long, current: CoffeeRoastApi) {
        if (generations.isCurrent(generation) && api === current)
            mutable.value = mutable.value.copy(error = "Live-Verbindung getrennt; Polling bleibt aktiv")
    }

    private suspend fun catchUp(current: CoffeeRoastApi, generation: Long) {
        catchUpMutex.withLock {
            repeat(8) {
                val page = current.telemetry(lastSequence)
                if (!generations.isCurrent(generation) || api !== current) return@withLock
                page.samples.forEach { accept(it, generation) }
                if (!page.more || page.samples.isEmpty()) return@withLock
            }
        }
    }

    private fun openSocket(current: CoffeeRoastApi, device: DeviceInfo, generation: Long) {
        val candidate = current.openLiveSocket(object : WebSocketListener() {
            override fun onMessage(webSocket: WebSocket, text: String) { runCatching { current.parseLiveTelemetry(text) }.onSuccess { accept(it, generation) } }
            override fun onFailure(webSocket: WebSocket, t: Throwable, response: Response?) = markSocketFailure(generation, current)
        }, device.livePort, device.livePath)
        synchronized(this) {
            if (generations.isCurrent(generation) && api === current) {
                socket?.cancel()
                socket = candidate
            } else candidate.cancel()
        }
    }

    @Synchronized private fun accept(sample: TelemetrySample, generation: Long) {
        if (!generations.isCurrent(generation)) return
        if (sample.sequence <= lastSequence) return
        lastSequence = sample.sequence
        val next = (mutable.value.history + sample).takeLast(600)
        mutable.value = mutable.value.copy(history = next, connected = true)
    }
}
