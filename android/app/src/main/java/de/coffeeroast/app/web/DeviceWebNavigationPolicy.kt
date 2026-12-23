package de.coffeeroast.app.web

import java.net.URI

internal data class DeviceWebNavigationPolicy(
    private val host: String,
    private val controlPort: Int,
    private val livePort: Int,
) {
    private val otaHost = "coffeeroast.michaelbeetz.de"

    fun allows(url: String): Boolean = runCatching {
        val candidate = URI(url)
        val port = if (candidate.port == -1) 80 else candidate.port
        candidate.scheme.equals("http", ignoreCase = true) &&
            candidate.host.equals(host, ignoreCase = true) &&
            port in setOf(controlPort, livePort) &&
            candidate.userInfo == null
    }.getOrDefault(false)

    fun allowsOtaResource(url: String): Boolean = runCatching {
        val candidate = URI(url)
        val normalizedPath = candidate.normalize().path
        candidate.scheme.equals("https", ignoreCase = true) &&
            candidate.host.equals(otaHost, ignoreCase = true) &&
            (candidate.port == -1 || candidate.port == 443) &&
            candidate.userInfo == null && candidate.fragment == null &&
            candidate.query == null &&
            (normalizedPath == "/firmware/ota/latest.json" ||
                normalizedPath.matches(Regex("/firmware/ota/coffeeroast-[A-Za-z0-9._-]+-signed\\.bin")))
    }.getOrDefault(false)

    fun allowsResource(url: String): Boolean = allows(url) || allowsOtaResource(url)

    companion object {
        fun from(baseUrl: String, livePort: Int): DeviceWebNavigationPolicy {
            val base = URI(baseUrl)
            require(base.scheme.equals("http", ignoreCase = true))
            require(!base.host.isNullOrBlank())
            val controlPort = if (base.port == -1) 80 else base.port
            require(controlPort in 1..65_535 && livePort in 1..65_535)
            return DeviceWebNavigationPolicy(base.host, controlPort, livePort)
        }
    }
}
