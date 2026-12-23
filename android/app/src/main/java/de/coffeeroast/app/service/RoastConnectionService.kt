package de.coffeeroast.app.service

import android.app.*
import android.content.Context
import android.content.Intent
import android.net.Network
import android.os.IBinder
import android.util.Log
import androidx.core.app.NotificationCompat
import de.coffeeroast.app.MainActivity
import de.coffeeroast.app.discovery.CoffeeRoastDiscovery
import de.coffeeroast.app.discovery.AutoConnectClaim
import de.coffeeroast.app.model.ControlAction
import de.coffeeroast.app.model.DeviceInfo
import de.coffeeroast.app.network.ApiException
import de.coffeeroast.app.network.CoffeeRoastApi
import de.coffeeroast.app.network.LocalAddressPolicy
import de.coffeeroast.app.runtime.ConnectionRuntime
import de.coffeeroast.app.security.CredentialStore
import kotlinx.coroutines.*
import kotlinx.coroutines.flow.firstOrNull
import kotlinx.coroutines.flow.mapNotNull
import java.security.MessageDigest



class RoastConnectionService : Service() {
    private data class ValidatedCandidate(
        val baseUrl: String,
        val api: CoffeeRoastApi,
        val device: DeviceInfo,
    )

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private var connectionJob: Job? = null
    private val attemptGuard = ConnectionAttemptGuard()
    private var preserveFailureOnDestroy = false

    override fun onCreate() { super.onCreate(); createChannel() }
    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        startForeground(NOTIFICATION_ID, notification("Röster wird gesucht …"))
        when (intent?.action) {
            ACTION_AUTOSTART -> if (!autoReconnectGate.isAllowed()) stopSelf() else {
                reconnectSavedOrDiscover()
            }
            ACTION_DISCOVER -> { autoReconnectGate.allowExplicitSearch(); reconnectSavedOrDiscover() }
            ACTION_CONNECT -> {
                autoReconnectGate.allowExplicitSearch()
                intent.getStringExtra(EXTRA_BASE_URL)?.let(::connectSpecific) ?: discoverAndConnect()
            }
            ACTION_CONTROL -> intent.getStringExtra(EXTRA_CONTROL)?.let { name ->
                scope.launch {
                    runCatching { ConnectionRuntime.control(ControlAction.valueOf(name)) }
                        .onFailure { ConnectionRuntime.fail(it.message ?: "Steueraktion fehlgeschlagen") }
                }
            }
            ACTION_DISCONNECT -> {
                autoReconnectGate.suppress()
                cancelAttempt()
                getSharedPreferences(SERVICE_PREFS, MODE_PRIVATE).edit().remove(LAST_BASE_URL).commit()
                ConnectionRuntime.disconnect()
                stopSelf()
            }
            null -> if (!autoReconnectGate.isAllowed()) stopSelf() else reconnectSavedOrDiscover()
        }
        return START_STICKY
    }

    private fun reconnectSavedOrDiscover() {
        getSharedPreferences(SERVICE_PREFS, MODE_PRIVATE).getString(LAST_BASE_URL, null)
            ?.let(::connectSpecific) ?: discoverAndConnect()
    }

    private fun discoverAndConnect() {
        val generation = beginAttempt()
        connectionJob = scope.launch {
            ConnectionRuntime.disconnect()
            ConnectionRuntime.searching()
            notifyStatus("Röster wird gesucht …")
            val claim = AutoConnectClaim()
            val claimed = try {
                withTimeoutOrNull(DISCOVERY_TIMEOUT_MS) {
                    CoffeeRoastDiscovery(this@RoastConnectionService).devices()
                        .mapNotNull { candidate ->
                            ensureAttempt(generation)
                            val canonical = runCatching {
                                LocalAddressPolicy.normalizeHttpBaseUrl(candidate.baseUrl)
                            }.getOrNull() ?: return@mapNotNull null
                            if (!claim.shouldValidate(candidate.validationKey)) return@mapNotNull null
                            val validated = validateCandidate(canonical, generation, candidate.network)
                                ?: return@mapNotNull null
                            if (claim.claim(candidate.validationKey)) validated else null
                        }
                        .firstOrNull()
                }
            } catch (error: CancellationException) {
                throw error
            } catch (_: Throwable) {
                null
            }
            ensureAttempt(generation)
            if (claimed == null) {
                ConnectionRuntime.fail("Kein kompatibler CoffeeRoast-Röster gefunden")
                notifyStatus("Kein Röster gefunden")
                preserveFailureOnDestroy = true
                stopSelf()
                return@launch
            }
            if (!establishConnection(claimed, generation)) {
                ConnectionRuntime.fail("Automatische Kopplung fehlgeschlagen")
                notifyStatus("Kopplung fehlgeschlagen")
                preserveFailureOnDestroy = true
                stopSelf()
                return@launch
            }
            monitorConnection(generation)
        }
    }

    private fun connectSpecific(baseUrl: String) {
        val generation = beginAttempt()
        connectionJob = scope.launch {
            var failures = 0
            while (currentCoroutineContext().isActive) {
                if (connectCandidate(baseUrl, generation)) {
                    failures = 0
                    monitorConnection(generation)
                    ensureAttempt(generation)
                } else {
                    failures += 1
                    ConnectionRuntime.fail("Röster vorübergehend nicht erreichbar – neuer Versuch läuft")
                    notifyStatus("Verbindung unterbrochen · neuer Versuch")
                }
                delay((RETRY_DELAY_BASE_MS * failures.coerceIn(1, 6)).coerceAtMost(RETRY_DELAY_MAX_MS))
            }
        }
    }

    private suspend fun connectCandidate(baseUrl: String, generation: Long): Boolean {
        ensureAttempt(generation)
        val canonicalUrl = runCatching { LocalAddressPolicy.normalizeHttpBaseUrl(baseUrl) }.getOrNull()
            ?: return false
        val candidate = validateCandidate(canonicalUrl, generation) ?: return false
        return establishConnection(candidate, generation)
    }

    private suspend fun validateCandidate(
        canonicalUrl: String,
        generation: Long,
        network: Network? = null,
    ): ValidatedCandidate? = try {
        ensureAttempt(generation)
        val client = network?.let(CoffeeRoastApi::networkBoundClient) ?: CoffeeRoastApi.defaultClient()
        val probe = CoffeeRoastApi(canonicalUrl, client)
        val device = probe.device()
        ensureAttempt(generation)
        if (!device.supportsAutoEnrollment) {
            throw ApiException("AUTO_ENROLLMENT_UNAVAILABLE", "Firmware unterstützt keine automatische Kopplung")
        }
        ValidatedCandidate(canonicalUrl, probe, device)
    } catch (error: CancellationException) {
        throw error
    } catch (error: Throwable) {
        Log.w(LOG_TAG, "Candidate validation failed: ${error.javaClass.simpleName}: ${error.message}")
        null
    }

    private suspend fun establishConnection(candidate: ValidatedCandidate, generation: Long): Boolean {
        return runCatching {
            ensureAttempt(generation)
            val probe = candidate.api
            val device = candidate.device
            val store = CredentialStore(this@RoastConnectionService)
            val key = credentialKey(device)
            val stableClientId = store.stableClientId()
            var credentials = store.load(key)
            if (credentials != null && credentials.clientId != stableClientId) {
                store.remove(key)
                credentials = null
            }
            connectWithSingleReEnrollment(
                stored = credentials,
                enroll = { probe.enroll(stableClientId, device) },
                save = {
                    ensureAttempt(generation)
                    store.save(key, it)
                },
                remove = { store.remove(key) },
                connect = { ConnectionRuntime.connect(candidate.api, it, candidate.device) },
                isAuthenticationFailure = { it is ApiException && it.status in setOf(401, 403) },
                ensureCurrent = { ensureAttempt(generation) },
            )
            ensureAttempt(generation)
            check(ConnectionRuntime.state.value.connected)
            check(getSharedPreferences(SERVICE_PREFS, MODE_PRIVATE).edit()
                .putString(LAST_BASE_URL, candidate.baseUrl).commit())
            notifyStatus("Mit ${device.hostname} verbunden")
            scope.launch { ConnectionRuntime.loadSupplemental(candidate.api) }
            true
        }.getOrElse { error ->
            if (error is CancellationException) throw error
            Log.w(LOG_TAG, "Connection attempt failed: ${error.javaClass.simpleName}: ${error.message}")
            false
        }
    }

    private suspend fun monitorConnection(generation: Long) {
        var pollCount = 0U
        var failures = 0
        while (currentCoroutineContext().isActive) {
            delay(2_000)
            ensureAttempt(generation)
            val refreshed = runCatching { ConnectionRuntime.refresh() }.isSuccess
            if (refreshed) failures = 0 else failures += 1
            pollCount += 1U
            if (pollCount % 5U == 0U) runCatching { ConnectionRuntime.maintainLease() }
            val state = ConnectionRuntime.state.value
            val text = state.roast?.let {
                "${it.state} · ${it.temperatureC?.let { t -> "%.1f °C".format(t) } ?: "Sensor –"}"
            } ?: "CoffeeRoast im lokalen Netz"
            notifyStatus(text)
            if (failures >= 3) {
                var recovered = false
                for (attempt in 0 until RECONNECT_MAX_ATTEMPTS) {
                    ensureAttempt(generation)
                    delay((RECONNECT_DELAY_BASE_MS shl attempt).coerceAtMost(RECONNECT_DELAY_MAX_MS))
                    if (ConnectionRuntime.reconnect()) { recovered = true; break }
                }
                if (recovered) failures = 0
            }
        }
    }

    private fun beginAttempt(): Long {
        connectionJob?.cancel()
        preserveFailureOnDestroy = false
        return attemptGuard.begin()
    }

    private fun cancelAttempt() {
        attemptGuard.invalidate()
        connectionJob?.cancel()
        connectionJob = null
    }

    private fun ensureAttempt(generation: Long) {
        attemptGuard.requireCurrent(generation)
    }

    private fun notifyStatus(text: String) {
        getSystemService(NotificationManager::class.java).notify(NOTIFICATION_ID, notification(text))
    }

    private fun notification(text: String): Notification {
        val open = PendingIntent.getActivity(this, 0, Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        val disconnect = PendingIntent.getService(this, 1,
            Intent(this, RoastConnectionService::class.java).setAction(ACTION_DISCONNECT),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.stat_notify_sync)
            .setContentTitle("CoffeeRoast Verbindung")
            .setContentText(text)
            .setContentIntent(open)
            .setOngoing(true)
            .addAction(0, "Verbindung trennen", disconnect)
            .build()
    }

    private fun createChannel() {
        getSystemService(NotificationManager::class.java).createNotificationChannel(
            NotificationChannel(CHANNEL_ID, "Röstverbindung", NotificationManager.IMPORTANCE_LOW)
        )
    }

    override fun onDestroy() {
        cancelAttempt()
        scope.cancel()
        if (preserveFailureOnDestroy) ConnectionRuntime.closeTransportPreservingState()
        else ConnectionRuntime.disconnect()
        super.onDestroy()
    }

    companion object {
        const val ACTION_AUTOSTART = "de.coffeeroast.AUTOSTART"
        const val ACTION_DISCOVER = "de.coffeeroast.DISCOVER"
        const val ACTION_CONNECT = "de.coffeeroast.CONNECT"
        const val ACTION_CONTROL = "de.coffeeroast.CONTROL"
        const val ACTION_DISCONNECT = "de.coffeeroast.DISCONNECT"
        const val EXTRA_BASE_URL = "baseUrl"
        const val EXTRA_CONTROL = "control"
        private const val CHANNEL_ID = "roast_connection"
        private const val NOTIFICATION_ID = 1001
        private const val LOG_TAG = "CoffeeRoastConnect"
        private const val SERVICE_PREFS = "roast_connection_service"
        private const val LAST_BASE_URL = "lastBaseUrl"
        private const val DISCOVERY_TIMEOUT_MS = 30_000L
        private const val RETRY_DELAY_BASE_MS = 1_000L
        private const val RETRY_DELAY_MAX_MS = 6_000L
        private const val RECONNECT_MAX_ATTEMPTS = 5
        private const val RECONNECT_DELAY_BASE_MS = 250L
        private const val RECONNECT_DELAY_MAX_MS = 4_000L
        private val autoReconnectGate = AutoReconnectGate()

        fun credentialKey(device: DeviceInfo): String = MessageDigest.getInstance("SHA-256")
            .digest(device.stableIdentity.toByteArray(Charsets.UTF_8))
            .joinToString("") { "%02x".format(it.toInt() and 0xFF) }

        fun autostart(context: Context) {
            context.startForegroundService(Intent(context, RoastConnectionService::class.java)
                .setAction(ACTION_AUTOSTART))
        }

        fun discover(context: Context) {
            context.startForegroundService(Intent(context, RoastConnectionService::class.java)
                .setAction(ACTION_DISCOVER))
        }

        fun connect(context: Context, baseUrl: String) {
            val canonicalUrl = LocalAddressPolicy.normalizeHttpBaseUrl(baseUrl)
            context.startForegroundService(Intent(context, RoastConnectionService::class.java)
                .setAction(ACTION_CONNECT).putExtra(EXTRA_BASE_URL, canonicalUrl))
        }

        fun control(context: Context, action: ControlAction) = context.startForegroundService(
            Intent(context, RoastConnectionService::class.java).setAction(ACTION_CONTROL)
                .putExtra(EXTRA_CONTROL, action.name)
        )
    }
}
