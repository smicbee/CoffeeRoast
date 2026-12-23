package de.coffeeroast.app.web

import java.nio.file.Files
import java.nio.file.Path
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** Packaging check only. Runtime interactions are exercised by the shared browser suite. */
class DeviceUiFanSettingsAssetTest {
    @Test
    fun bundledControllerContainsBothIndependentFanTransactions() {
        val asset = sequenceOf(
            Path.of("src/main/assets/device-ui.html"),
            Path.of("app/src/main/assets/device-ui.html"),
        ).firstOrNull(Files::isRegularFile)
        assertTrue("generated controller asset must exist", asset != null)
        val html = String(Files.readAllBytes(asset!!), Charsets.UTF_8)
        assertFalse(html.contains("__BUILTIN_RECIPE_CATALOG__"))
        listOf(
            "api/v1/fan/limit",
            "api/v1/machine-calibration/fan",
            "X-Fan-Limit-Centipercent",
            "X-Fan-Limit-Revision",
            "X-Fan-Limit-Confirm",
            "X-Expected-Pid-Version",
            "Absolute Lüfterobergrenze",
            "Lüfterreferenz speichern",
            "Automatik übernehmen",
            "fanRequestedCentipercent",
            "fanRecipeFactorMicros",
            "fanLimitActive",
        ).forEach { marker -> assertTrue("missing shared fan contract: $marker", html.contains(marker)) }
    }
}
