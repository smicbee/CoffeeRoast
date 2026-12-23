package de.coffeeroast.app.web

import java.nio.file.Files
import java.nio.file.Path
import org.junit.Assert.assertTrue
import org.junit.Test

class DeviceUiInterpolationAssetTest {
    @Test
    fun bundledTemperatureRenderersUseSharedInterpolation() {
        val asset = sequenceOf(Path.of("src/main/assets/device-ui.html"), Path.of("app/src/main/assets/device-ui.html"))
            .first(Files::isRegularFile)
        val html = String(Files.readAllBytes(asset), Charsets.UTF_8)
        assertTrue("shared shape-preserving interpolation must be bundled", html.contains("function interpolatedDisplaySegments("))
        for (name in listOf("drawChart", "drawComparableRecipeCurve", "drawCurveOnCanvas", "drawLogChart")) {
            val renderer = html.lineSequence().first { it.startsWith("function $name(") }
            assertTrue("$name must route through the shared interpolation renderer",
                renderer.contains("interpolatedDisplaySegments(") || renderer.contains("drawInterpolatedDisplayPath("))
        }
    }
}
