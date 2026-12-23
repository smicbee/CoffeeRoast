package de.coffeeroast.app.network

import org.junit.Assert.*
import org.junit.Test
import java.net.InetAddress

class LocalAddressPolicyTest {
    @Test fun acceptsOnlyLocalTargets() {
        assertEquals("http://192.168.50.55/", LocalAddressPolicy.normalizeHttpBaseUrl("http://192.168.50.55"))
        assertEquals("https://roaster.local:8443/", LocalAddressPolicy.normalizeHttpBaseUrl("https://roaster.local:8443"))
        assertTrue(LocalAddressPolicy.isLocalHost("fd00::1"))
        assertTrue(LocalAddressPolicy.isLocalHost("fe80::1234"))
        assertFalse(LocalAddressPolicy.isLocalHost("2001:4860:4860::8888"))
        assertFalse(LocalAddressPolicy.isLocalHost("8.8.8.8"))
        assertFails("https://example.com")
        assertFails("http://user:pass@roaster.local")
    }

    @Test fun canonicalizesEquivalentCredentialTargets() {
        val canonical = LocalAddressPolicy.normalizeHttpBaseUrl("http://roaster.local")
        assertEquals(canonical, LocalAddressPolicy.normalizeHttpBaseUrl("http://roaster.local/"))
        assertEquals(canonical, LocalAddressPolicy.normalizeHttpBaseUrl("http://roaster.local/ignored/path"))
    }

    @Test fun resolvedPeersMustAlsoRemainLocal() {
        assertTrue(LocalAddressPolicy.isLocalAddress(InetAddress.getByName("192.168.50.117")))
        assertTrue(LocalAddressPolicy.isLocalAddress(InetAddress.getByName("127.0.0.1")))
        assertTrue(LocalAddressPolicy.isLocalAddress(InetAddress.getByName("fd00::1")))
        assertFalse(LocalAddressPolicy.isLocalAddress(InetAddress.getByName("8.8.8.8")))
        assertFalse(LocalAddressPolicy.isLocalAddress(InetAddress.getByName("2001:4860:4860::8888")))
    }

    private fun assertFails(value: String) { try { LocalAddressPolicy.normalizeHttpBaseUrl(value); fail("must reject $value") } catch (_: IllegalArgumentException) {} }
}
