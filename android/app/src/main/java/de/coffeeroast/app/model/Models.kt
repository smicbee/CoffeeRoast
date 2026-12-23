package de.coffeeroast.app.model

data class DeviceInfo(
    val product: String,
    val firmware: String,
    val hardware: String,
    val deviceId: String,
    val hostname: String,
    val apiVersion: Int,
    val protocol: Int,
    val livePort: Int,
    val livePath: String,
    val autoEnrollment: Boolean,
    val autoEnrollmentPath: String,
    val autoEnrollmentScope: String,
) {
    val stableIdentity: String get() = deviceId
    val supportsAutoEnrollment: Boolean get() =
        autoEnrollment &&
            autoEnrollmentPath == "/api/v1/auth/enroll" &&
            autoEnrollmentScope == "full-access"
}
data class RoastState(val state: String, val fault: String, val deviceTimeMs: Long, val elapsedMs: Long, val temperatureC: Double?, val targetC: Double, val heaterPermille: Int, val fanAppliedPermille: Int, val activeRecipeId: String = "")
data class TelemetrySample(val sequence: Long, val deviceTimeMs: Long, val state: String, val fault: String, val temperatureC: Double?, val targetC: Double, val heaterPermille: Int, val fanAppliedPermille: Int)
data class TelemetryPage(val samples: List<TelemetrySample>, val more: Boolean)
data class RoastLogSummary(val id: String, val recipeRevision: Long, val frameCount: Long, val bytes: Long, val finished: Boolean, val endReason: String, val issue: String)
data class DeviceCredentials(val clientId: String, val token: String)
enum class ControlAction(val wireName: String) { START("start"), PAUSE("pause"), RESUME("resume"), STOP("stop"), ACKNOWLEDGE_FAILSAFE("ack-failsafe") }
val validRoastStates = setOf("IDLE", "PREHEAT", "READY", "ROASTING", "PAUSED", "INTERRUPTED", "COOLING", "COMPLETED", "FAULT")
