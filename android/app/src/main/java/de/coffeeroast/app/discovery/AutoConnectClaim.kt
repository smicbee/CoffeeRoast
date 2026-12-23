package de.coffeeroast.app.discovery

/** Session-scoped first-valid guard. A fresh instance is created for every explicit search. */
internal class AutoConnectClaim {
    private val seen = mutableSetOf<String>()
    private var claimedUrl: String? = null

    @Synchronized fun shouldValidate(canonicalUrl: String): Boolean =
        claimedUrl == null && seen.add(canonicalUrl)

    @Synchronized fun claim(canonicalUrl: String): Boolean {
        if (claimedUrl != null || canonicalUrl !in seen) return false
        claimedUrl = canonicalUrl
        return true
    }

    @Synchronized fun winner(): String? = claimedUrl
}
