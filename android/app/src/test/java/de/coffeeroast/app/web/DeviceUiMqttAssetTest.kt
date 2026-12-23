package de.coffeeroast.app.web

import java.nio.file.Files
import java.nio.file.Path
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class DeviceUiMqttAssetTest {
    @Test
    fun bundledAssetContainsMqttConfigurationFlow() {
        val asset = Path.of("src/main/assets/device-ui.html")
        assertTrue("bundled device-ui.html must exist", Files.isRegularFile(asset))
        val html = String(Files.readAllBytes(asset), Charsets.UTF_8)
        assertFalse(html.contains("__BUILTIN_RECIPE_CATALOG__"))
        listOf(
            "id=\"mqttBroker\"",
            "id=\"mqttPassword\"",
            "id=\"mqttClearPassword\"",
            "function mqttSettingsHeaders",
            "function loadMqttSettings",
            "persistencePending",
            "Fernstart über MQTT wird nicht unterstützt",
        ).forEach { marker -> assertTrue("missing MQTT asset marker: $marker", html.contains(marker)) }
    }
}
