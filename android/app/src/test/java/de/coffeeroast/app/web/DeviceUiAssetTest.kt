package de.coffeeroast.app.web

import java.nio.file.Files
import java.nio.file.Path
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** Guards the bundled WebView document against shipping the pre-batch UI again. */
class DeviceUiAssetTest {
    @Test
    fun bundledAssetContainsBatchControlAndApiPath() {
        val asset = sequenceOf(
            Path.of("src/main/assets/device-ui.html"),
            Path.of("app/src/main/assets/device-ui.html"),
        ).firstOrNull(Files::isRegularFile)
        assertTrue("bundled device-ui.html must exist", asset != null)
        val html = String(Files.readAllBytes(asset!!), Charsets.UTF_8)
        assertFalse("generated asset must not contain the recipe catalog placeholder", html.contains("__BUILTIN_RECIPE_CATALOG__"))
        listOf(
            "id=\"liveMass\"",
            "function batchMassLocked",
            "function queueLiveBatchMass",
            "api/v1/state",
            "api/v1/control/",
        ).forEach { marker -> assertTrue("missing bundled UI marker: $marker", html.contains(marker)) }
    }
}