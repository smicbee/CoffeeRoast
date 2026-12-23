package de.coffeeroast.app.service

import de.coffeeroast.app.model.DeviceInfo
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Test

class DeviceCredentialKeyTest {
    private fun device(deviceId: String, hostname: String = "coffeeroast-a1b2c3") = DeviceInfo(
        "CoffeeRoast", "2.0.0-core22", "CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8",
        deviceId, hostname, 1, 5, 81, "/api/v1/live", true, "/api/v1/auth/enroll", "full-access",
    )

    @Test fun keyIsStableAcrossIpAndHostnameChangesBecauseItUsesDeviceId() {
        val first = RoastConnectionService.credentialKey(device("cr-001122aabbcc"))
        val renamed = RoastConnectionService.credentialKey(device("cr-001122aabbcc", "renamed-roaster"))
        assertEquals(first, renamed)
        assertEquals(64, first.length)
    }

    @Test fun distinctDeviceIdentitiesDoNotShareTokens() {
        assertNotEquals(
            RoastConnectionService.credentialKey(device("cr-001122aabbcc")),
            RoastConnectionService.credentialKey(device("cr-001122aabbdd")),
        )
    }
}
