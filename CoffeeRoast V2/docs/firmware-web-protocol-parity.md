# Desktop-, Firmware- und Web-Parität

Desktop-Basis: `codex/fix-bugs-and-crashes` bei `2c96788`. Aktuelle integrierte Basis: `main` bei `2a05fb0`. Die beim Merge beibehaltene Main-Firmware enthält – anders als der isolierte Desktop-Branch – bereits `get status`.

## Serielles Protokoll

- 115200 Baud, 8N1, kein Flow Control, `\n` als Befehlsabschluss.
- `hello` → `popcorn roaster`.
- `get status` → `state=...,temp=...,heater=...,fan=...,fanTarget=...,errors=...,healthyReadings=...,failsafeLatched=...,version=...,protocol=...,hardware=...`.
- `reset failsafe` → `failsafe reset` nur bei Heizung 0, Lüfter mindestens 50 und mindestens drei gesunden Messungen; sonst `failsafe reset denied`.
- `get info` → `product=CoffeeRoast,firmware=1.3.2,protocol=3,hardware=CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8`.
- `get temp`, `get fan` und `get setpoint` liefern eine numerische Zeile.
- `set fan N` und `set setpoint N` antworten nicht.
- `Failsafe!` kann spontan zwischen Antworten eintreffen.

Die Website serialisiert alle Operationen in einer FIFO-Warteschlange und akzeptiert je Request nur das erwartete Antwortformat. Spontane Failsafe-/Bootzeilen können damit nicht mehr als Temperatur oder Lüfterwert fehlinterpretiert werden. Der Regelzyklus verwendet den atomaren Status, sodass Temperatur und reale Ausgänge aus demselben Zeitpunkt stammen.

## Versions- und Hardwarekompatibilität

Die empfohlene Firmware meldet drei unabhängige Kennungen:

- Firmware `1.3.2`;
- Protokoll `3`;
- Hardware `CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8`.

Nur Protokoll 3 mit der exakten Hardwarekennung gilt als voll kompatibel. Eine Firmware mit `get status`, aber ohne Versionsfelder wird als Legacy erkannt und bleibt zur bewussten Rückwärtskompatibilität steuerbar. Eine vorhandene, aber falsche Protokoll- oder Hardwarekennung blockiert den Heizstart. Der Web-Flasher stellt ausschließlich das verifizierte 8-MB-Merged-Image für die CoffeeRoast-RevA.2-Platine mit ESP32-S3-WROOM-1-N8R8 bereit.

## Sicherer Ablauf

### Verbinden

1. Port öffnen und DTR setzen.
2. ESP32-Auto-Reset abwarten; `hello` bis 10 Sekunden wiederholen.
3. Bootmeldungen ignorieren und `get status` vollständig parsen.
4. Erst danach verbunden melden und die reale Temperatur anzeigen.

### Lüftervorbereitung

Diese Phase dient ausschließlich dazu, die gewählte Lüftergeschwindigkeit sicher anzufahren und zu bestätigen. Sie heizt die Kammer nicht vor.

1. vorhandenen Controllerstatus und Firmwarekompatibilität prüfen; ein separater Bestätigungsdialog entfällt;
2. sofort `set setpoint 0` senden;
3. danach `set fan <Startwert>` senden;
4. Heizung während der gesamten Phase strikt bei 0 halten;
5. ohne bestätigten gerampten Ist-Lüfter von mindestens PWM 40 nach 10 Sekunden in den Failsafe wechseln;
6. nach Lüfterbestätigung direkt Zustand `ready`, weiterhin mit Heizung 0;
7. positive Heizleistung ist erst nach einem ausdrücklichen Röststart im Zustand `running` zulässig.

### Rösten

Je Zyklus: Lüfterziel senden, realen Lüfter prüfen, erst danach Heizwert senden, dann atomaren Status lesen. Rezept-Kp/Ki/Kd und Zukunftsziel werden tatsächlich verwendet. PID-Aktualisierung maximal alle drei Sekunden, dynamische Gains, frühes Heizlimit 170 und Lüfterkurve entsprechen dem Branch. Auto-Drop nach Zeit oder Temperatur bleibt beim Start erhalten. RoR nutzt 30 Sekunden inklusive negativer Werte; First Crack wird nur bei `expect_fc > 0` erkannt; DTR und Live-Phase werden angezeigt.

### Abkühlen/Failsafe

Abkühlen sendet zuerst Heizung 0 und danach das Lüfterziel 255. Anders als der fehlerhafte Desktop-Code bleibt die Kühlung bis unter 60 °C aktiv. Im Failsafe wird die Heizung sofort auf 0 gesetzt und ausschließlich das Lüfterziel auf 255 angehoben; der reale PWM-Ausgang läuft weiterhin über die Firmware-Rampe mit höchstens 2 PWM-Schritten je 50 ms und springt nicht auf volle Leistung.

## Firmware-Härtung

- Temperatur bleibt `float`; NaN und unplausible Werte werden vor Übernahme geprüft.
- Nach einem schlechten ersten Wert kann der Sensor nach drei konsistenten plausiblen Messungen neu synchronisieren, statt dauerhaft bei 0 zu hängen.
- `get status` meldet den tatsächlich am SSR angewendeten Heizwert.
- Zusätzlich zur Web-Sperre verhindert ein Firmware-Interlock jeden SSR-Ausgang, solange der reale gerampte Lüfter PWM 50 nicht erreicht hat.

## Bewusst korrigierte Desktop-Bugs

- instabiler Handshake ohne Newline/Bootwartezeit;
- unkoordinierte serielle Requests und blinde Antwortzuordnung;
- unsichere beziehungsweise widersprüchliche Vorheizlogik; ersetzt durch reine Lüftervorbereitung ohne Heizung;
- gelöschter Zeit-Auto-Drop in `runCurve()`;
- Profilende durch Clamp unerreichbar;
- Rezept-PID ignoriert;
- First Crack bei `expect_fc = 0` sofort ausgelöst;
- Kühlung nur mit Röstlüfterkurve statt Vollleistung;
- Failsafe-Lüfter 200 statt 255.

## Session V2 (neuer Multiclient-Vertrag)

> **Neu:** Diese Sektion beschreibt den Session-V2-Vertrag. Die vorherigen Sektionen sind bewusst als Kompatibilitätsgeschichte des seriellen/V1-Webpfads erhalten; sie sind nicht die Session-V2-Quelle der Wahrheit. Legacy `running` bedeutet in V2 `roasting`; legacy `failsafe` bedeutet V2 `fault` (zusätzlich kann `failsafeLatched` gesetzt sein). Diese Wörter sind keine gültigen V2-Zustände.

- Die ESP32-Firmware ist alleinige Zustands- und Sicherheitsautorität. Im Stations-LAN läuft pro Client eine langlebige, multiplexte WebSocket-Verbindung für `hello`/`welcome`, Snapshot, geordnete kritische Ereignisse, koaleszierbare Telemetrie, Befehle, `commandAck`/`commandResult`, Ping/Pong und Resync.
- HTTP-Bootstrap entdeckt Versionen und führt für V2 zu `/api/v2/session`; der Endpunkt akzeptiert nur V2. Ein falscher erster Frame schließt mit WebSocket 1002 ohne JSON-V2-Close. Androids nativer Dienst ist alleiniger Netzwerkeigentümer; die WebView rendert nur den vom Dienst gelieferten Zustand.
- V2 nutzt die lowercase-Firmwarezustände `idle`, `ready`, `preheat`, `roasting`, `paused`, `interrupted`, `cooling`, `completed`, `fault`. `recipeId` und `recipeRevision` sind immer als Paar vorhanden (beide null oder beide befüllt); erhaltene Rezeptdaten dürfen auch in `preheat`, `cooling`, `completed` und `interrupted` bestehen bleiben.
- Normale Steuerung verwendet optimistische Nebenläufigkeit (`expectedStateRevision`) und idempotente globale `requestId`s, nicht ein dauerhaft exklusives Lease. Start/Pause/Resume/Acknowledge verlangen eine Integer-Revision; STOP darf integer oder null sein, blockiert nie an einem Mismatch und protokolliert eine beobachtete Integer diagnostisch. `stop` ist lease-unabhängig, priorisiert und darf bei bereits sicherem Zustand `no_op` liefern.
- **Bewusstes Shared-LAN-Modell:** Jede Quelle im ESP32-Stationsubnetz darf die fünf Runtime-Befehle beobachten und senden, einschließlich STOP. Recovery-AP, nicht-stationäre Interfaces sowie geroutete/WAN-Quellen werden für V2 abgelehnt. OTA, Kalibrierung und WLAN bleiben authentifizierte, gesperrte HTTP-Adminpfade; V2 hat keinen Admin-Befehl. IDs sind keine Credentials; lokale Interlocks bleiben maßgeblich. Stärkere Authentifizierung ist eine künftige Protokollversion.
- Normative Anfangsgrenzen sind: 4096-Byte-Frame, sechs Sessions, Event-Ring 64, Befehlswarteschlange 16 plus `stopPriorityLatches:1` und `stopCorrelationsPerSession:1`, genau 32 feste Idempotenz-Slots mit exakt 120 Sekunden Terminal-Aufbewahrung, je Session 16 Critical-Referenzen/ein Telemetrie-Slot/8192 ausstehende serialisierte Bytes und 5000-ms-Ausführungsfrist. Jeder Slot ist durch das exakte Komposit `(requestId, typedFingerprint)` bestimmt; verschiedene Fingerprints derselben ID belegen jeweils einen dieser 32 Slots, ohne unbounded Side-Table. Ein globaler STOP-Latch darf gleichzeitige STOP-Intentionen koaleszieren; pro Session ist nur eine ausstehende STOP-Korrelation erlaubt. Weitere unterschiedliche STOP-Versuche werden `busy`/`queue_full` abgelehnt, exakte Duplikate verwenden die ursprüngliche Korrelation. Bei Überlauf wird `slow_client` gesendet, soweit möglich, dann getrennt.
- Jeder gültige Versuch prüft zuerst das exakte Komposit. ACK und Ergebnis tragen immer das maschinenlesbare `retryDisposition`: `retained` bedeutet, dass der exakte `(requestId,typedFingerprint)`-Record/das Ergebnis existiert und ein exakter Retry innerhalb der Aufbewahrung Sequenz/Ergebnis wiederverwendet; `not_retained` ist ausschließlich die unaufgezeichnete Überlast-Ausnahme. Aktive exakte Duplikate sind `in_flight` mit ursprünglicher Sequenz, retained Duplikate `duplicate` mit exakter Ergebniswiederholung. Eine andere Fingerprint bei derselben nicht abgelaufenen ID ist ein Konflikt: Gibt es einen freien/abgelaufenen Slot, wird ein separates Konfliktrecord mit neuer monotoner `commandSeq` reserviert, `rejected`/`request_id_reused` und danach `conflict`/`request_id_reused` gesendet und exakt 120 Sekunden retained; Wiederholung dieses Komposits verwendet dieselbe Sequenz/Antwort und verändert den ursprünglichen Record nie. Ist kein Slot reservierbar (alle 32 nicht abgelaufen oder in-flight), greift vor `RECEIVED` die einzige ausdrücklich unaufgezeichnete Überlast-Ausnahme: neue Sequenz, `rejected`/`queue_full` mit `not_retained`, danach `busy`/`queue_full` mit `not_retained`, keine Ausführung/Retention; nach Backoff darf ein Retry eine neue Sequenz/neue Admission erhalten. Jeder andere ACK/Result, auch recorded command-queue busy, ist `retained`. Für jedes neue Komposit mit Slot wird atomar `RECEIVED` und die nächste monotone Sequenz reserviert; normale Annahme ist genau `RECEIVED -> QUEUED -> Ausführung -> terminal`, STOP bleibt trotz Prioritäts-Latch `RECEIVED -> QUEUED -> terminal`. ACK folgt der Admission und steht vor dem Ergebnis; beide tragen dieselbe Disposition; das Terminalergebnis wird vor Broadcast/Reply retained. Clients verzweigen auf `retryDisposition` und leiten es nie allein aus `queue_full` ab. `stateRevision` ändert sich genau dann, wenn `changed:true`.
- Nach dem individuellen Ablauf der 120 Sekunden liegt ein Terminal-Komposit außerhalb der Retry-Garantie und darf als neue Anfrage behandelt werden. Clients müssen einen frischen Snapshot holen und eine noch nie verwendete `requestId` einsetzen; `expectedStateRevision` bleibt der Sicherheits-Schutz gegen stale Re-Execution. Es gibt keine History-expired-Antwort.
- **Verlust-/Korrelationsregeln (Laufzeit/Client, bewusst außerhalb des JSON-Schemas):** ACK und Ergebnis werden ausschließlich über das exakte Tupel `(bootId, requestId, commandSeq)` korreliert; der Client behält zusätzlich den gesendeten typisierten Fingerprint. ACK allein mit `retained` führt nach 5000 ms plus begrenztem Transportaufschlag zu Reconnect/Resync und bei unverändertem Boot zum erneuten Senden derselben `requestId` und desselben Fingerprints (niemals eine neue ID), um `in_flight` oder `duplicate` samt gespeichertem Ergebnis zu erhalten. Bei `not_retained` wurde der Befehl nie ausgeführt; nach begrenztem Backoff darf derselbe Verbund erneut gesendet werden und erhält eine neue `commandSeq`/Admission. Ein Ergebnis allein ist mit seiner `retryDisposition` maßgeblich und wird genau einmal angewandt; nicht auf ACK warten. Bei weder ACK noch Ergebnis bzw. Verbindungsverlust zuerst reconnecten und einen autoritativen Snapshot holen; bei gleichem Boot nur bei weiter bestehender Intention denselben Verbund wiederholen, bei geändertem Boot niemals den alten Befehl wiederholen, sondern erst nach Benutzer-/Istzustandsentscheidung einen neuen Befehl mit neuer `requestId` senden. Abweichende `commandSeq` oder `retryDisposition` ist `protocol_error`: nichts still verwerfen oder automatisch neu befehlen, sondern schließen/reconnecten, vollständig resynchronisieren und das Unknown-Result-Verfahren anwenden. Disposition nie allein aus `queue_full` ableiten und kein Terminalergebnis erfinden.

Der vollständige Vertrag samt Bounds, Befehlslebenszyklus, kanonischen JSON-Beispielen und strengem Draft-2020-12-Schema steht in `docs/protocol/session-v2.md` und `docs/protocol/session-v2.schema.json`.
