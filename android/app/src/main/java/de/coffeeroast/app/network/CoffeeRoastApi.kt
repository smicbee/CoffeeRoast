package de.coffeeroast.app.network

import android.net.Network
import de.coffeeroast.app.model.*
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import okhttp3.*
import okhttp3.HttpUrl.Companion.toHttpUrl
import okhttp3.RequestBody.Companion.toRequestBody
import org.json.JSONObject
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.io.InputStream
import java.net.UnknownHostException
import java.util.UUID
import java.util.concurrent.TimeUnit

class ApiException(val code: String, message: String, val status: Int? = null) : IOException(message)

class CoffeeRoastApi(baseUrl: String, private val client: OkHttpClient = defaultClient()) {
    val baseUrl: String = LocalAddressPolicy.normalizeHttpBaseUrl(baseUrl)
    @Volatile var credentials: DeviceCredentials? = null
    @Volatile private var lease: String? = null

    suspend fun pair(clientId: String, pairingCode: String): DeviceCredentials {
        require(clientId.matches(Regex("[A-Za-z0-9._-]{1,32}")) && pairingCode.matches(Regex("[0-9a-f]{32}")))
        val json = execute("api/v1/auth/exchange", "POST", false, mapOf("X-Client-Id" to clientId, "X-Pairing-Code" to pairingCode))
        val token = json.optString("token")
        if (!token.matches(Regex("[0-9a-fA-F]{64}"))) throw ApiException("INVALID_PAIRING_RESPONSE", "Ungültiges Pairing-Token")
        return DeviceCredentials(clientId, token.lowercase()).also { credentials = it }
    }

    suspend fun enroll(clientId: String, device: DeviceInfo): DeviceCredentials {
        require(clientId.matches(Regex("[A-Za-z0-9._-]{1,32}")))
        if (!device.supportsAutoEnrollment) {
            throw ApiException("AUTO_ENROLLMENT_UNAVAILABLE", "Automatische Kopplung wird nicht unterstützt")
        }
        val json = execute(device.autoEnrollmentPath.removePrefix("/"), "POST", false,
            mapOf("X-Client-Id" to clientId))
        val token = json.optString("token")
        if (!token.matches(Regex("[0-9a-f]{64}")) || json.optString("scope") != "full-access" ||
            !json.optBoolean("persistent", false)) {
            throw ApiException("INVALID_ENROLLMENT_RESPONSE", "Ungültige Registrierungsantwort")
        }
        return DeviceCredentials(clientId, token).also { credentials = it }
    }

    suspend fun device(): DeviceInfo {
        val j = execute("api/v1/device")
        val result = DeviceInfo(
            j.optString("product"), j.optString("firmware"), j.optString("hardware"),
            j.optString("deviceId"), j.optString("hostname"),
            j.optInt("apiVersion", -1), j.optInt("protocol", -1),
            j.optInt("livePort", -1), j.optString("livePath"),
            j.optBoolean("autoEnrollment", false), j.optString("autoEnrollmentPath"),
            j.optString("autoEnrollmentScope"),
        )
        if (result.product != "CoffeeRoast" || result.apiVersion != 1 || result.protocol < 5 ||
            result.hardware.isBlank() || !result.deviceId.matches(Regex("cr-[0-9a-f]{12}")) ||
            !result.hostname.matches(Regex("[A-Za-z0-9.-]{1,63}")) ||
            result.livePort !in 1..65_535 || result.livePath != "/api/v1/live") {
            throw ApiException("INCOMPATIBLE_DEVICE", "Inkompatibler CoffeeRoast-Controller")
        }
        return result
    }

    suspend fun checkAuth() { execute("api/v1/auth/check", auth = true) }
    suspend fun state(): RoastState = parseState(execute("api/v1/state"))
    suspend fun telemetry(afterSequence: Long): TelemetryPage {
        require(afterSequence >= 0)
        val j = execute("api/v1/telemetry?afterSeq=$afterSequence")
        val array = j.optJSONArray("samples") ?: throw ApiException("INVALID_TELEMETRY", "Samples fehlen")
        require(array.length() <= 4) { "Zu viele Samples" }
        return TelemetryPage(List(array.length()) { parseTelemetry(array.getJSONObject(it)) }, j.optBoolean("more", false))
    }

    suspend fun logs(): List<RoastLogSummary> {
        val result = mutableListOf<RoastLogSummary>()
        var offset = 0
        repeat(4) {
            val j = execute("api/v1/logs?offset=$offset", auth = true)
            val array = j.optJSONArray("logs") ?: throw ApiException("INVALID_LOG_LIST", "Logliste fehlt")
            if (array.length() > 5) throw ApiException("INVALID_LOG_LIST", "Logseite zu groß")
            repeat(array.length()) { index ->
                val item = array.getJSONObject(index)
                val summary = RoastLogSummary(item.optString("id"), item.optLong("recipeRevision", -1), item.optLong("frameCount", -1), item.optLong("bytes", -1), item.optBoolean("finished"), item.optString("endReason"), item.optString("issue"))
                if (!summary.id.matches(Regex("[0-9a-f]{16}")) || summary.recipeRevision < 0 || summary.frameCount !in 0..4000 || summary.bytes < 0) throw ApiException("INVALID_LOG_LIST", "Ungültige Log-Metadaten")
                result += summary
            }
            if (!j.optBoolean("more", false)) return result
            val next = j.optInt("nextOffset", -1)
            if (next <= offset || next > 20) throw ApiException("INVALID_LOG_LIST", "Log-Paginierung ohne Fortschritt")
            offset = next
        }
        return result
    }

    suspend fun acquireLease(): String {
        val headers = lease?.let { mapOf("X-Control-Lease" to it) }.orEmpty()
        val value = execute("api/v1/control/lease", "POST", true, headers).optString("lease")
        if (!value.matches(Regex("[0-9a-fA-F]{16}"))) throw ApiException("INVALID_LEASE", "Ungültige Control-Lease")
        lease = value.lowercase()
        return lease!!
    }

    suspend fun heartbeatLease(): Boolean {
        val current = lease ?: return false
        val response = execute("api/v1/control/lease/heartbeat", "POST", true,
            mapOf("X-Control-Lease" to current))
        return response.optBoolean("ok", false) && response.optLong("expiresInMs", 0L) in 1..15_000
    }

    suspend fun control(action: ControlAction): JSONObject {
        val headers = mutableMapOf("X-Request-Id" to UUID.randomUUID().toString())
        if (action != ControlAction.STOP) headers["X-Control-Lease"] = acquireLease()
        return execute("api/v1/control/${action.wireName}", "POST", true, headers)
    }

    fun openLiveSocket(listener: WebSocketListener, livePort: Int = 81,
                       livePath: String = "/api/v1/live"): WebSocket {
        require(livePort in 1..65_535 && livePath == "/api/v1/live")
        val http = baseUrl.toHttpUrl().newBuilder().port(livePort).encodedPath(livePath).build()
        val request = Request.Builder().url(http).build()
        return client.newWebSocket(request, listener)
    }

    fun parseLiveTelemetry(text: String): TelemetrySample {
        val envelope = runCatching { JSONObject(text) }.getOrElse { throw ApiException("INVALID_LIVE_JSON", "Ungültige Live-Nachricht") }
        if (envelope.optString("type") != "telemetry") throw ApiException("INVALID_LIVE_TYPE", "Unbekannte Live-Nachricht")
        return parseTelemetry(envelope.optJSONObject("sample") ?: throw ApiException("INVALID_TELEMETRY", "Live-Sample fehlt"))
    }

    private suspend fun execute(path: String, method: String = "GET", auth: Boolean = false, headers: Map<String, String> = emptyMap()): JSONObject = withContext(Dispatchers.IO) {
        val request = Request.Builder().url(baseUrl.toHttpUrl().resolve(path) ?: throw ApiException("INVALID_URL", "Ungültiger API-Pfad"))
            .header("Connection", "close")
            .apply { headers.forEach { (name, value) -> header(name, value) }; if (auth) applyAuth() }
            .method(method, if (method == "GET") null else ByteArray(0).toRequestBody(null)).build()
        client.newCall(request).execute().use { response ->
            val bytes = readBounded(response.body.byteStream(), response.code)
            val body = bytes.toString(Charsets.UTF_8)
            val json = runCatching { JSONObject(body.ifBlank { "{}" }) }.getOrElse { throw ApiException("INVALID_JSON", "Ungültige Geräteantwort", response.code) }
            if (!response.isSuccessful) throw ApiException(json.optString("error", "HTTP_${response.code}"), "Gerät lehnt Anfrage ab", response.code)
            json
        }
    }

    private fun Request.Builder.applyAuth(): Request.Builder {
        val c = credentials ?: throw ApiException("AUTH_REQUIRED", "Pairing erforderlich")
        return header("Authorization", "Bearer ${c.token}").header("X-Client-Id", c.clientId).header("Accept", "application/json")
    }

    private fun parseState(j: JSONObject): RoastState = RoastState(j.optString("state"), j.optString("fault"), j.optLong("deviceTimeMs", -1), j.optLong("elapsedMs", -1), nullableDouble(j, "temperatureC"), j.optDouble("targetC", Double.NaN), j.optInt("heaterPermille", -1), j.optInt("fanAppliedPermille", -1), j.optString("activeRecipeId")).also(::validateState)
    private fun parseTelemetry(j: JSONObject): TelemetrySample = TelemetrySample(j.optLong("seq", -1), j.optLong("deviceTimeMs", -1), j.optString("state"), j.optString("fault"), nullableDouble(j, "temperatureC"), j.optDouble("targetC", Double.NaN), j.optInt("heaterPermille", -1), j.optInt("fanAppliedPermille", -1)).also { require(it.sequence >= 1); validateValues(it.state, it.deviceTimeMs, it.temperatureC, it.targetC, it.heaterPermille, it.fanAppliedPermille) }
    private fun validateState(v: RoastState) { require(v.elapsedMs >= 0); validateValues(v.state, v.deviceTimeMs, v.temperatureC, v.targetC, v.heaterPermille, v.fanAppliedPermille) }
    private fun validateValues(state: String, time: Long, temperature: Double?, target: Double, heater: Int, fan: Int) {
        if (state !in validRoastStates || time !in 0..0xFFFFFFFFL || temperature?.let { !it.isFinite() || it !in -100.0..500.0 } == true || !target.isFinite() || target !in 0.0..500.0 || heater !in 0..1000 || fan !in 0..1000) throw ApiException("INVALID_STATE", "Ungültige Telemetriedaten")
    }
    private fun nullableDouble(j: JSONObject, key: String): Double? = if (j.isNull(key)) null else j.optDouble(key, Double.NaN)

    private fun readBounded(input: InputStream, status: Int): ByteArray {
        val output = ByteArrayOutputStream()
        val buffer = ByteArray(8_192)
        while (true) {
            val count = input.read(buffer)
            if (count < 0) break
            if (output.size() + count > MAX_JSON_BYTES) {
                buffer.fill(0)
                throw ApiException("RESPONSE_TOO_LARGE", "Geräteantwort überschreitet das Limit", status)
            }
            output.write(buffer, 0, count)
        }
        buffer.fill(0)
        return output.toByteArray()
    }

    companion object {
        private const val MAX_JSON_BYTES = 65_536

        fun defaultClient(): OkHttpClient = clientBuilder(Dns { hostname ->
            validateLocalAddresses(Dns.SYSTEM.lookup(hostname))
        }).build()

        fun networkBoundClient(network: Network): OkHttpClient = clientBuilder(Dns { hostname ->
            validateLocalAddresses(network.getAllByName(hostname).toList())
        }).socketFactory(network.socketFactory).build()

        private fun clientBuilder(dns: Dns) = OkHttpClient.Builder()
            .followRedirects(false)
            .followSslRedirects(false)
            .dns(dns)
            .connectTimeout(5, TimeUnit.SECONDS)
            .readTimeout(10, TimeUnit.SECONDS)
            .writeTimeout(10, TimeUnit.SECONDS)

        private fun validateLocalAddresses(addresses: List<java.net.InetAddress>): List<java.net.InetAddress> {
            if (addresses.isEmpty() || addresses.any { !LocalAddressPolicy.isLocalAddress(it) }) {
                throw UnknownHostException("Gerätehostname löst nicht ausschließlich lokal auf")
            }
            return addresses
        }
    }
}
