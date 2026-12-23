package de.coffeeroast.app.network

import java.net.URI
import java.net.InetAddress

object LocalAddressPolicy {
    fun normalizeHttpBaseUrl(value: String): String {
        val uri = runCatching { URI(value.trim()) }.getOrElse { throw IllegalArgumentException("Ungültige Geräteadresse") }
        require(uri.scheme == "http" || uri.scheme == "https") { "Nur HTTP(S) ist erlaubt" }
        require(uri.userInfo == null && uri.host != null && isLocalHost(uri.host)) { "Geräteadresse muss lokal und credential-frei sein" }
        require(uri.port in -1..65535 && uri.query == null && uri.fragment == null) { "Ungültige Geräteadresse" }
        return URI(uri.scheme, null, uri.host, uri.port, "/", null, null).toASCIIString()
    }

    fun isLocalHost(raw: String): Boolean {
        val host = raw.removePrefix("[").removeSuffix("]").lowercase()
        if (host == "localhost") return true
        if (host.contains(':')) {
            if (host == "::1") return true
            val first = host.substringBefore(':').toIntOrNull(16) ?: return false
            return first and 0xFFC0 == 0xFE80 || first and 0xFE00 == 0xFC00
        }
        if (!host.contains('.')) return host.matches(Regex("[a-z0-9-]+"))
        if (host.endsWith(".local") || host.endsWith(".lan") || host.endsWith(".home.arpa"))
            return host.matches(Regex("[a-z0-9.-]+"))
        val octets = host.split('.').map { it.toIntOrNull() ?: return false }
        if (octets.size != 4 || octets.any { it !in 0..255 }) return false
        return octets[0] == 10 || octets[0] == 127 ||
            octets[0] == 192 && octets[1] == 168 ||
            octets[0] == 172 && octets[1] in 16..31 ||
            octets[0] == 169 && octets[1] == 254
    }

    fun isLocalAddress(address: InetAddress): Boolean {
        if (address.isLoopbackAddress || address.isLinkLocalAddress || address.isSiteLocalAddress) return true
        val bytes = address.address
        if (bytes.size == 4) {
            val first = bytes[0].toInt() and 0xFF
            val second = bytes[1].toInt() and 0xFF
            return first == 10 || first == 127 || first == 192 && second == 168 ||
                first == 172 && second in 16..31 || first == 169 && second == 254
        }
        return bytes.size == 16 && (bytes[0].toInt() and 0xFE) == 0xFC
    }
}
