package de.coffeeroast.app.network

import de.coffeeroast.app.model.ControlAction
import de.coffeeroast.app.model.DeviceCredentials
import de.coffeeroast.app.model.DeviceInfo
import kotlinx.coroutines.runBlocking
import mockwebserver3.MockResponse
import mockwebserver3.MockWebServer
import org.junit.After
import org.junit.Assert.*
import org.junit.Before
import org.junit.Test

class CoffeeRoastApiTest {
    private lateinit var server: MockWebServer
    private lateinit var api: CoffeeRoastApi

    @Before fun setUp() {
        server = MockWebServer()
        server.start()
        api = CoffeeRoastApi(server.url("/").toString())
    }
    @After fun tearDown() { server.close() }

    @Test fun restRequestsDisableKeepAliveForEmbeddedHttpCompatibility() = runBlocking {
        server.enqueue(json("{\"product\":\"CoffeeRoast\",\"firmware\":\"2.0.0\",\"hardware\":\"test\",\"deviceId\":\"cr-001122aabbcc\",\"hostname\":\"coffeeroast-test\",\"apiVersion\":1,\"protocol\":5,\"livePort\":81,\"livePath\":\"/api/v1/live\"}"))
        api.device()
        assertEquals("close", server.takeRequest().headers["Connection"])
    }

    @Test fun pairingBindsClientAndAcceptsOnlySha256Token() = runBlocking {
        val token = "a".repeat(64)
        val pairingCode = "0123456789abcdef0123456789abcdef"
        server.enqueue(json("{\"token\":\"$token\"}"))
        val credentials = api.pair("android-test", pairingCode)
        assertEquals(DeviceCredentials("android-test", token), credentials)
        val request = server.takeRequest()
        assertEquals("/api/v1/auth/exchange", request.url.encodedPath)
        assertEquals("android-test", request.headers["X-Client-Id"])
        assertEquals(pairingCode, request.headers["X-Pairing-Code"])
        assertNull(request.headers["Authorization"])
    }

    @Test fun zeroTouchEnrollmentNeedsNoPairingCodeAndBindsClient() = runBlocking {
        val token = "a".repeat(64)
        server.enqueue(json("{\"token\":\"$token\",\"scope\":\"full-access\",\"persistent\":true}"))
        val credentials = api.enroll("android-0123456789abcdef01234567", autoEnrollDevice())
        assertEquals(DeviceCredentials("android-0123456789abcdef01234567", token), credentials)
        val request = server.takeRequest()
        assertEquals("/api/v1/auth/enroll", request.url.encodedPath)
        assertEquals("android-0123456789abcdef01234567", request.headers["X-Client-Id"])
        assertNull(request.headers["X-Pairing-Code"])
        assertNull(request.headers["Authorization"])
    }

    @Test fun autoEnrollmentCapabilityMatchesFirmwareFullAccessContract() {
        assertTrue(autoEnrollDevice().supportsAutoEnrollment)
        assertFalse(autoEnrollDevice().copy(autoEnrollmentScope = "local-control").supportsAutoEnrollment)
        assertFalse(autoEnrollDevice().copy(autoEnrollmentPath = "/unexpected").supportsAutoEnrollment)
    }

    @Test fun enrollmentRejectsWrongScopeOrCapability() = runBlocking {
        try {
            api.enroll("android-test", autoEnrollDevice().copy(autoEnrollment = false))
            fail("disabled enrollment must fail")
        } catch (error: ApiException) {
            assertEquals("AUTO_ENROLLMENT_UNAVAILABLE", error.code)
        }
        server.enqueue(json("{\"token\":\"${"b".repeat(64)}\",\"scope\":\"admin\",\"persistent\":true}"))
        try {
            api.enroll("android-test", autoEnrollDevice())
            fail("admin token response must fail closed")
        } catch (error: ApiException) {
            assertEquals("INVALID_ENROLLMENT_RESPONSE", error.code)
        }
    }

    @Test fun mutatingControlAcquiresLeaseAndBindsAuthentication() = runBlocking {
        api.credentials = DeviceCredentials("android-test", "b".repeat(64))
        server.enqueue(json("{\"lease\":\"0123456789abcdef\"}"))
        server.enqueue(json("{\"ok\":true}"))
        api.control(ControlAction.PAUSE)
        val lease = server.takeRequest()
        val action = server.takeRequest()
        assertEquals("/api/v1/control/lease", lease.url.encodedPath)
        assertEquals("/api/v1/control/pause", action.url.encodedPath)
        assertEquals("Bearer ${"b".repeat(64)}", action.headers["Authorization"])
        assertEquals("android-test", action.headers["X-Client-Id"])
        assertEquals("0123456789abcdef", action.headers["X-Control-Lease"])
        assertFalse(action.headers["X-Request-Id"].isNullOrBlank())
    }

    @Test fun stopIsImmediateAndDoesNotAcquireLease() = runBlocking {
        api.credentials = DeviceCredentials("android-test", "c".repeat(64))
        server.enqueue(json("{\"ok\":true}"))
        api.control(ControlAction.STOP)
        val action = server.takeRequest()
        assertEquals("/api/v1/control/stop", action.url.encodedPath)
        assertNull(action.headers["X-Control-Lease"])
        assertEquals(1, server.requestCount)
    }

    @Test fun leaseHeartbeatRenewsCurrentLease() = runBlocking {
        api.credentials = DeviceCredentials("android-test", "e".repeat(64))
        server.enqueue(json("{\"lease\":\"0123456789abcdef\"}"))
        server.enqueue(json("{\"ok\":true,\"expiresInMs\":14000}"))
        api.acquireLease()
        assertTrue(api.heartbeatLease())
        server.takeRequest()
        val heartbeat = server.takeRequest()
        assertEquals("/api/v1/control/lease/heartbeat", heartbeat.url.encodedPath)
        assertEquals("0123456789abcdef", heartbeat.headers["X-Control-Lease"])
    }

    @Test fun liveSocketDoesNotExposeBearerToken() {
        api.credentials = DeviceCredentials("android-test", "f".repeat(64))
        server.enqueue(MockResponse.Builder().code(404).build())
        val socket = api.openLiveSocket(object : okhttp3.WebSocketListener() {}, server.port)
        val request = server.takeRequest()
        assertNull(request.headers["Authorization"])
        assertNull(request.headers["X-Client-Id"])
        socket.cancel()
    }

    @Test fun stateUsesUppercaseFirmwareContract() = runBlocking {
        server.enqueue(json("{\"state\":\"IDLE\",\"fault\":\"NONE\",\"deviceTimeMs\":1,\"elapsedMs\":0,\"temperatureC\":25.0,\"targetC\":0.0,\"heaterPermille\":0,\"fanAppliedPermille\":0}"))
        assertEquals("IDLE", api.state().state)
    }

    @Test fun redirectsAreNotFollowedDuringDeviceValidation() = runBlocking {
        server.enqueue(MockResponse.Builder().code(302).addHeader("Location", "http://example.com/api/v1/device").build())
        try {
            api.device()
            fail("redirect must be rejected")
        } catch (error: ApiException) {
            assertEquals(302, error.status)
        }
        assertEquals(1, server.requestCount)
    }

    @Test fun oversizedJsonIsRejectedBeforeParsing() = runBlocking {
        server.enqueue(json("{\"padding\":\"${"x".repeat(70_000)}\"}"))
        try { api.device(); fail("oversized response must fail") }
        catch (error: ApiException) { assertEquals("RESPONSE_TOO_LARGE", error.code) }
    }

    @Test fun logPaginationIsBoundedAndValidated() = runBlocking {
        server.enqueue(json("{\"total\":6,\"offset\":0,\"logs\":[${summary("0000000000000001")},${summary("0000000000000002")}],\"more\":true,\"nextOffset\":2}"))
        server.enqueue(json("{\"total\":6,\"offset\":2,\"logs\":[${summary("0000000000000003")}],\"more\":false,\"nextOffset\":3}"))
        api.credentials = DeviceCredentials("android-test", "d".repeat(64))
        val logs = api.logs()
        assertEquals(listOf("0000000000000001", "0000000000000002", "0000000000000003"), logs.map { it.id })
        assertEquals("2", server.takeRequest().let { server.takeRequest().url.queryParameter("offset") })
    }

    private fun summary(id: String) = "{\"id\":\"$id\",\"recipeRevision\":1,\"frameCount\":50,\"bytes\":4800,\"finished\":true,\"endReason\":\"Completed\",\"issue\":\"None\"}"
    private fun autoEnrollDevice() = DeviceInfo(
        "CoffeeRoast", "2.0.0-core22", "CoffeeRoast-RevA2", "cr-001122aabbcc",
        "coffeeroast-a1b2c3",
        1, 5, 81, "/api/v1/live", true, "/api/v1/auth/enroll", "full-access",
    )
    private fun json(body: String) = MockResponse.Builder().code(200).addHeader("Content-Type", "application/json").body(body).build()
}
