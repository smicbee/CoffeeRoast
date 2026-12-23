package de.coffeeroast.app.web

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DeviceWebNavigationPolicyTest {
    private val policy = DeviceWebNavigationPolicy.from("http://192.168.50.117", 81)

    @Test fun acceptsDeviceUiAndLivePort() {
        assertTrue(policy.allows("http://192.168.50.117/"))
        assertTrue(policy.allows("http://192.168.50.117/api/v1/state"))
        assertTrue(policy.allows("http://192.168.50.117:81/api/v1/live"))
    }

    @Test fun rejectsForeignHostsSchemesAndPorts() {
        assertFalse(policy.allows("http://192.168.50.118/"))
        assertFalse(policy.allows("https://192.168.50.117/"))
        assertFalse(policy.allows("http://192.168.50.117:8080/"))
        assertFalse(policy.allows("file:///etc/passwd"))
        assertFalse(policy.allows("intent://settings"))
        assertFalse(policy.allows("http://user@192.168.50.117/"))
    }

    @Test fun allowsOnlyThePinnedHttpsOtaResourcePath() {
        assertTrue(policy.allowsResource("https://coffeeroast.michaelbeetz.de/firmware/ota/latest.json"))
        assertTrue(policy.allowsResource("https://coffeeroast.michaelbeetz.de/firmware/ota/coffeeroast-2.0.0-core148-signed.bin"))
        assertFalse(policy.allows("https://coffeeroast.michaelbeetz.de/firmware/ota/latest.json"))
        assertFalse(policy.allowsResource("http://coffeeroast.michaelbeetz.de/firmware/ota/latest.json"))
        assertFalse(policy.allowsResource("https://coffeeroast.michaelbeetz.de/index.html"))
        assertFalse(policy.allowsResource("https://evil.example/firmware/ota/latest.json"))
        assertFalse(policy.allowsResource("https://coffeeroast.michaelbeetz.de/firmware/ota/../manifest-current.json"))
        assertFalse(policy.allowsResource("https://coffeeroast.michaelbeetz.de/firmware/ota/other.json"))
        assertFalse(policy.allowsResource("https://coffeeroast.michaelbeetz.de/firmware/ota/latest.json?redirect=1"))
    }
}
