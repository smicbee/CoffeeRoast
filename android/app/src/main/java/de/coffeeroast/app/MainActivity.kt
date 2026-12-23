package de.coffeeroast.app

import android.Manifest
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.viewModels
import androidx.compose.foundation.layout.*
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material3.*
import androidx.compose.runtime.*
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import de.coffeeroast.app.model.*
import de.coffeeroast.app.runtime.ConnectionUiState
import de.coffeeroast.app.web.DeviceControllerView

class MainActivity : ComponentActivity() {
    private val viewModel by viewModels<MainViewModel>()
    private val notifications = registerForActivityResult(ActivityResultContracts.RequestPermission()) { }
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        if (android.os.Build.VERSION.SDK_INT >= 33) notifications.launch(Manifest.permission.POST_NOTIFICATIONS)
        setContent { CoffeeRoastTheme { CoffeeRoastApp(viewModel) } }
    }
}

@Composable private fun CoffeeRoastTheme(content: @Composable () -> Unit) = MaterialTheme(colorScheme = darkColorScheme(primary = Color(0xFFFF8A3D), secondary = Color(0xFF48D1CC), surface = Color(0xFF171A1F)), content = content)

@Composable fun CoffeeRoastApp(viewModel: MainViewModel) {
    val connection by viewModel.connection.collectAsStateWithLifecycle()
    Surface(Modifier.fillMaxSize().safeDrawingPadding()) {
        if (connection.connected) ConnectedApp(connection, viewModel::control)
        else ConnectScreen(connection, viewModel::search)
    }
}

@Composable private fun ConnectedApp(state: ConnectionUiState, control: (ControlAction) -> Unit) {
    DeviceControllerView(
        baseUrl = state.baseUrl,
        livePort = state.device?.livePort ?: 81,
        modifier = Modifier.fillMaxSize(),
    )
}

@Composable private fun ConnectScreen(state: ConnectionUiState, search: () -> Unit) {
    Box(Modifier.fillMaxSize().padding(24.dp), contentAlignment = Alignment.Center) {
        Card(Modifier.fillMaxWidth()) {
            Column(Modifier.padding(24.dp), verticalArrangement = Arrangement.spacedBy(14.dp),
                horizontalAlignment = Alignment.CenterHorizontally) {
                Text("CoffeeRoast", style = MaterialTheme.typography.headlineLarge,
                    fontWeight = FontWeight.Bold)
                CircularProgressIndicator()
                Text(
                    if (state.connecting) "Suche einen kompatiblen Röster im lokalen Netz …"
                    else "Keine Verbindung zum Röster",
                    style = MaterialTheme.typography.bodyLarge,
                )
                Text(
                    "Der erste validierte CoffeeRoast-Röster wird automatisch gekoppelt und verbunden. " +
                        "Es ist kein Pairing-Code erforderlich.",
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                state.error?.let { Text(it, color = MaterialTheme.colorScheme.error) }
                Button(search, enabled = !state.connecting,
                    modifier = Modifier.fillMaxWidth().heightIn(min = 48.dp)) {
                    Text("Röster erneut suchen")
                }
                Text("Discovery: _coffeeroast._tcp.local · Nur lokale Adressen werden akzeptiert.",
                    style = MaterialTheme.typography.bodySmall)
            }
        }
    }
}

@Composable private fun NativeDashboard(state: ConnectionUiState, control: (ControlAction) -> Unit) {
    val roast = state.roast
    LazyColumn(Modifier.fillMaxSize().padding(20.dp), verticalArrangement = Arrangement.spacedBy(12.dp)) {
        item { Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween, verticalAlignment = Alignment.CenterVertically) { Column { Text(roast?.state ?: "Verbunden", style = MaterialTheme.typography.headlineMedium, fontWeight = FontWeight.Bold); Text(state.device?.hardware.orEmpty(), style = MaterialTheme.typography.bodySmall) }; AssistChip(onClick = {}, label = { Text(if (state.error == null) "LIVE" else "POLLING") }) } }
        item { Card { Column(Modifier.fillMaxWidth().padding(20.dp)) { Text("Bohnentemperatur"); Text(roast?.temperatureC?.let { "%.1f °C".format(it) } ?: "–", style = MaterialTheme.typography.displayMedium, color = MaterialTheme.colorScheme.primary); Text("Ziel ${roast?.targetC?.let { "%.1f °C".format(it) } ?: "–"}") } } }
        item { Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(10.dp)) { Metric("Heizung", roast?.heaterPermille ?: 0, Modifier.weight(1f)); Metric("Lüfter", roast?.fanAppliedPermille ?: 0, Modifier.weight(1f)) } }
        item { Text("Steuerung", fontWeight = FontWeight.Bold); Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) { Button({ control(ControlAction.START) }, enabled = roast?.state == "READY", modifier = Modifier.weight(1f).heightIn(min = 48.dp)) { Text("Start") }; Button({ control(ControlAction.PAUSE) }, enabled = roast?.state == "ROASTING", modifier = Modifier.weight(1f).heightIn(min = 48.dp)) { Text("Pause") } }; Spacer(Modifier.height(8.dp)); Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.spacedBy(8.dp)) { OutlinedButton({ control(ControlAction.RESUME) }, enabled = roast?.state == "PAUSED", modifier = Modifier.weight(1f).heightIn(min = 48.dp)) { Text("Weiter") }; Button({ control(ControlAction.STOP) }, enabled = roast?.state in setOf("PREHEAT", "ROASTING", "PAUSED", "COOLING"), colors = ButtonDefaults.buttonColors(containerColor = MaterialTheme.colorScheme.error), modifier = Modifier.weight(1f).heightIn(min = 48.dp)) { Text("STOP") } }; if (roast?.state == "FAULT") { Spacer(Modifier.height(8.dp)); OutlinedButton({ control(ControlAction.ACKNOWLEDGE_FAILSAFE) }, Modifier.fillMaxWidth().heightIn(min = 48.dp)) { Text("Failsafe bestätigen") } } }
        item { Text("Gespeicherte Röstungen", fontWeight = FontWeight.Bold) }
        items(state.logs, key = { it.id }) { log -> OutlinedCard(Modifier.fillMaxWidth()) { Column(Modifier.padding(12.dp)) { Text("Lauf ${log.id}", fontWeight = FontWeight.Bold); Text("${log.frameCount} Frames · ${if (log.finished) log.endReason else "unvollständig"} · ${log.issue}") } } }
        item { Text("Live-Verlauf", fontWeight = FontWeight.Bold) }
        items(state.history.takeLast(30).reversed(), key = { it.sequence }) { sample -> Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.SpaceBetween) { Text("#${sample.sequence} · ${sample.state}"); Text(sample.temperatureC?.let { "%.1f °C".format(it) } ?: "–") } }
        state.error?.let { item { Text(it, color = MaterialTheme.colorScheme.error) } }
    }
}

@Composable private fun Metric(label: String, permille: Int, modifier: Modifier) { Card(modifier) { Column(Modifier.padding(16.dp)) { Text(label); Text("%.1f %%".format(permille / 10.0), style = MaterialTheme.typography.headlineSmall); LinearProgressIndicator({ permille / 1000f }, Modifier.fillMaxWidth()) } } }
