package de.coffeeroast.app.network

import com.fasterxml.jackson.databind.ObjectMapper
import com.networknt.schema.JsonSchemaFactory
import com.networknt.schema.SpecVersion
import org.json.JSONObject
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class SessionProtocolFixtureTest {
    private val baselineNames = setOf("welcome", "snapshot", "telemetry", "command-ack", "command-result-applied", "command-result-stale", "command-result-conflict", "reset-required", "unknown-type", "oversize", "wrong-event-sequence", "wrong-telemetry-sequence", "wrong-boot")
    private val mapper = ObjectMapper()
    private val factory = JsonSchemaFactory.getInstance(SpecVersion.VersionFlag.V202012)

    @Test fun canonicalFixturesHaveConsistentClassification() {
        val index = JSONObject(resource("fixtures/session-v2/index.json"))
        val schema = factory.getSchema(mapper.readTree(resource("session-v2.schema.json")))
        val rootDevice = index.getString("expectedDeviceId")
        val rootBoot = index.getString("expectedBoot")
        val names = index.getJSONObject("cases").keys().asSequence().toList()
        assertTrue(names.containsAll(baselineNames))
        names.forEach { name ->
            val meta = index.getJSONObject("cases").getJSONObject(name)
            val raw = resource("fixtures/session-v2/${meta.getString("file")}")
            val message = JSONObject(raw)
            val canonicalSchemaValid = schema.validate(mapper.readTree(raw)).isEmpty()
            val frameValid = raw.toByteArray(Charsets.UTF_8).size <= 4096
            val runtimeValid = canonicalSchemaValid && frameValid && runtimeValid(message, meta, rootDevice, rootBoot)
            assertEquals("$name schema", meta.getString("schema") == "valid", canonicalSchemaValid)
            assertEquals("$name frame", meta.getString("frame") == "valid", frameValid)
            assertEquals("$name runtime", meta.getString("runtime") == "valid", runtimeValid)
        }
    }

    @Test fun baselineTelemetryAndResetCausalityIsMonotone() {
        val welcome = JSONObject(resource("fixtures/session-v2/welcome.json"))
        val snapshot = JSONObject(resource("fixtures/session-v2/snapshot.json"))
        val telemetry = JSONObject(resource("fixtures/session-v2/telemetry.json"))
        val reset = JSONObject(resource("fixtures/session-v2/reset-required.json"))
        for (m in listOf(welcome, snapshot)) {
            assertEquals("cr-esp32-01", m.getString("deviceId")); assertEquals("boot-20260901-a", m.getString("bootId"))
            assertEquals(42, m.getLong("eventSeq")); assertEquals(901, m.getLong("telemetrySeq")); assertEquals(18, m.getLong("stateRevision"))
        }
        assertEquals(902, telemetry.getLong("telemetrySeq")); assertEquals(19, telemetry.getLong("stateRevision"))
        assertEquals("cursor_too_old", reset.getString("reason")); assertEquals(43, reset.getLong("eventSeq")); assertEquals(902, reset.getLong("telemetrySeq")); assertEquals(19, reset.getLong("stateRevision"))
        assertTrue(reset.getLong("stateRevision") >= snapshot.getLong("stateRevision"))
    }

    @Test fun appliedAckPrecedesAndCorrelatesWithResult() {
        val index = JSONObject(resource("fixtures/session-v2/index.json")); val cases = index.getJSONObject("cases")
        val names = cases.keys().asSequence().toList()
        assertTrue(names.containsAll(baselineNames))
        assertTrue(names.indexOf("command-ack") >= 0)
        assertTrue(names.indexOf("command-result-applied") >= 0)
        val ack = JSONObject(resource("fixtures/session-v2/command-ack.json")); val result = JSONObject(resource("fixtures/session-v2/command-result-applied.json"))
        for (key in listOf("deviceId", "bootId", "requestId", "commandSeq", "retryDisposition")) assertEquals(key, ack.get(key), result.get(key))
        assertEquals("accepted", ack.getString("admission")); assertEquals("applied", result.getString("outcome")); assertTrue(result.getBoolean("changed")); assertEquals(19, result.getLong("stateRevision"))
        assertEquals(cases.getJSONObject("command-ack").getString("causalGroup"), cases.getJSONObject("command-result-applied").getString("causalGroup"))
    }

    @Test fun staleConflictAndCursorMismatchSemanticsAreExact() {
        val stale = JSONObject(resource("fixtures/session-v2/command-result-stale.json")); val conflict = JSONObject(resource("fixtures/session-v2/command-result-conflict.json"))
        assertEquals(listOf("cr-esp32-01", "boot-20260901-a", "android-michael-01:000043", 78L, "stale", false, "state_revision_mismatch", "retained"), values(stale))
        assertEquals(listOf("cr-esp32-01", "boot-20260901-a", "android-michael-01:000044", 79L, "conflict", false, "request_id_reused", "retained"), values(conflict))
        val index = JSONObject(resource("fixtures/session-v2/index.json")); val cases = index.getJSONObject("cases")
        assertEquals(44, JSONObject(resource("fixtures/session-v2/wrong-event-sequence.json")).getLong("eventSeq")); assertEquals(43, cases.getJSONObject("wrong-event-sequence").getLong("nextEventSeq"))
        assertEquals(904, JSONObject(resource("fixtures/session-v2/wrong-telemetry-sequence.json")).getLong("telemetrySeq")); assertEquals(902, cases.getJSONObject("wrong-telemetry-sequence").getLong("nextTelemetrySeq"))
        assertNotEquals(index.getString("expectedBoot"), JSONObject(resource("fixtures/session-v2/wrong-boot.json")).getString("bootId"))
    }

    private fun values(m: JSONObject) = listOf(m.getString("deviceId"), m.getString("bootId"), m.getString("requestId"), m.getLong("commandSeq"), m.getString("outcome"), m.getBoolean("changed"), m.getString("reasonCode"), m.getString("retryDisposition"))
    private fun runtimeValid(m: JSONObject, meta: JSONObject, device: String, boot: String): Boolean {
        if (m.optString("deviceId") != device || m.optString("bootId") != boot || m.optString("type") != meta.getString("expectedType")) return false
        if (meta.has("expectedStateRevision") && m.optLong("stateRevision", Long.MIN_VALUE) != meta.getLong("expectedStateRevision")) return false
        if (m.has("eventSeq") && m.getLong("eventSeq") != (if (m.optString("type") == "event" || m.optString("type") == "resetRequired") 43L else 42L)) return false
        if (m.has("telemetrySeq") && m.getLong("telemetrySeq") != (if (m.optString("type") == "telemetry" || m.optString("type") == "resetRequired") 902L else 901L)) return false
        if (meta.has("expectedRequestId") && (m.optString("requestId") != meta.getString("expectedRequestId") || m.optLong("commandSeq", -1) != meta.getLong("expectedCommandSeq"))) return false
        if (meta.has("admission") && m.optString("admission") != meta.getString("admission")) return false
        if (meta.has("retryDisposition") && m.optString("retryDisposition") != meta.getString("retryDisposition")) return false
        if (meta.has("outcome") && (m.optString("outcome") != meta.getString("outcome") || m.optBoolean("changed", !meta.getBoolean("changed")) != meta.getBoolean("changed") || m.optString("retryDisposition") != meta.getString("retryDisposition") || m.optString("reasonCode") != meta.optString("reasonCode"))) return false
        if (meta.has("reason") && m.optString("reason") != meta.getString("reason")) return false
        if (meta.has("eventKind") && m.optString("eventKind") != meta.getString("eventKind")) return false
        return true
    }
    private fun resource(name: String): String = requireNotNull(javaClass.classLoader?.getResourceAsStream(name)) { name }.bufferedReader(Charsets.UTF_8).use { it.readText() }
}
