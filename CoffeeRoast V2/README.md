# CoffeeRoast V2 Web

Moderne, browserbasierte Neuimplementierung der bisherigen `iRoastControl`-Anwendung.

## Funktionen

- direkte USB/COM-Verbindung zum ESP32 über die Web Serial API; nach der ersten Freigabe wird die USB-Kennung gespeichert und beim nächsten Seitenbesuch automatisch wieder verbunden
- Ablaufbasis: `codex/fix-bugs-and-crashes` bei Referenzcommit `2c96788`
- sichere Lüftervorbereitung: Heizung bleibt durchgehend 0, die gewählte Lüftergeschwindigkeit wird gerampt und bestätigt; erst der anschließende Röststart darf Heizleistung anfordern
- Firmware 2.0 unter `../firmware/standalone-v2`; Vorgänger v1.3.2 mit robustem Temperatursensor-Resync, hardwareseitigem SSR-Lüfterinterlock sowie Firmware-/Protokoll-/Hardwarekennung
- Browser-Flasher ausschließlich für die CoffeeRoast-RevA.2-Platine mit ESP32-S3-WROOM-1-N8R8, 8 MB Quad-Flash und 8 MB OPI-PSRAM
- exakte Firmware-/Protokoll-/Hardwareprüfung nach dem Flashen
- PID-Einstellungen werden pro Browserprofil in `localStorage` gespeichert und bei Rezeptwechseln sowie nach einem Reload wiederhergestellt
- neue Standardwerte ohne gespeicherte Browserkonfiguration: Kp `1.5`, Ki `0.7`, Kd `3.55`
- Lüfter-Softstart auch im Failsafe: Ziel 255, Istwert maximal 2 PWM-Schritte je 50 ms
- serialisierte Kommunikation mit atomarem `get status`-Polling
- Auto-Drop nach Zeit/Temperatur, 30-Sekunden-RoR, First Crack, DTR und Live-Phasen
- kompatibel mit dem bestehenden Textprotokoll (`hello`, `get temp`, `get status`, `get fan`, `set setpoint`, `set fan`)
- Zustände: Leerlauf, Lüftervorbereitung, bereit, Rösten, Abkühlen und Failsafe
- Import und Auswahl der bestehenden `.kpro`-Rezepte
- PID-Regelung, Auto-Drop und temperaturabhängige Lüfterkurve
- rund geglättete monotone PCHIP-Kurve zwischen allen Rezeptstützpunkten, mit stetigen Tangenten und ohne Überschwinger in monotonen Abschnitten
- eingebaute Simulation ohne Hardware
- responsiver Canvas-Live-Plot und CSV-Export
- instrumentenorientierte Desktop-/Mobile-Oberfläche mit dominantem Plot, separaten Temperatur-/RoR-Achsen, eigenen Heizung-/Lüfterspuren, Pointer-/Tastatur-Tooltip und 48-px-Klasse für mobile Aktionen
- keine serverseitige Gerätefreigabe: der Browser spricht lokal mit dem vom Benutzer ausgewählten USB-Gerät
- isolierter `NetworkDeviceSession`-Vertrag für autonome Standalone-Geräte (API v1 / Protokoll 4+): Gerätezustand und Telemetrie sind die einzige Zustandsquelle; die Session besitzt bewusst keine PID-, Heater- oder Fan-Ausgabemethoden

## Browser

Web Serial benötigt einen Chromium-Browser wie Chrome oder Edge und einen sicheren Kontext (`https://` oder `localhost`). Firefox und Safari unterstützen Web Serial derzeit nicht. Simulation und Rezeptanzeige funktionieren trotzdem.

Beim ersten Verbinden kann das Öffnen des COM-Ports den ESP32 automatisch neu starten. CoffeeRoast V2 wartet deshalb auf den Bootvorgang und wiederholt den `hello`-Handshake bis zu 10 Sekunden. Falls weiterhin keine Antwort kommt, andere Serial-Monitore schließen, den richtigen USB-/COM-Port wählen und erneut verbinden.

## Lokal starten

```bash
python3 -m http.server 4173 --directory "CoffeeRoast V2"
```

Dann `http://localhost:4173/` in Chrome/Edge öffnen.

## Firmware direkt installieren

Die Website bindet ESP Web Tools ein. In Chrome oder Edge über HTTPS:

1. Eine laufende Röstung beenden und den Röster abkühlen lassen.
2. Den normalen Controller in der Website trennen.
3. Im Bereich **Firmware** die empfohlene RevA.2-Version `2.0.0-core251` auswählen.
4. Ausschließlich die angeschlossene **CoffeeRoast-RevA.2-Platine mit ESP32-S3-WROOM-1-N8R8** auswählen.
5. Nach dem Flashen öffnet die Website den neu gestarteten Controller erneut und zeigt die eigene Bestätigung „Verifiziert“ erst nach einem echten `hello`- und `status`-Abruf. Firmwareversion `2.0.0-core251`, Protokoll `5` und Hardware `CoffeeRoast-RevA2-ESP32-S3-WROOM-1-N8R8` müssen exakt übereinstimmen. Falls der Browser den Port nicht automatisch erneut öffnen kann, **Installierte Version prüfen** anklicken und denselben ESP auswählen.

Zuordnung Firmware / Web-App / Platinen, gepinnte Werkzeugversionen und Quellstand: [`../firmware/standalone-v2/RELEASES.md`](../firmware/standalone-v2/RELEASES.md). `firmware/releases.json` enthält hier nur die im Repository liegende Version; das Archiv des Webservers ist umfangreicher und darf bei einer Veröffentlichung nicht überschrieben werden.

Build des beheizbaren Images (nur Ausgabe nach `$OUTPUT`, keine Veröffentlichung):

```bash
ARDUINO_CLI=/pfad/zu/arduino-cli bash "CoffeeRoast V2/firmware/build.sh"
```

Der Flasher überschreibt Programm und Einstellungen. Er ist nicht für ESP32-, ESP32-C3- oder ESP32-S2-Boards bestimmt.

## Protokoll- und Ablaufprüfung

Details: [`docs/firmware-web-protocol-parity.md`](docs/firmware-web-protocol-parity.md)

```bash
node "CoffeeRoast V2/tests/protocol-parity.test.mjs"
node "CoffeeRoast V2/tests/engine-flow.test.mjs"
node "CoffeeRoast V2/tests/firmware-simulator.test.mjs"
node "CoffeeRoast V2/tests/device-session.test.mjs"
node "CoffeeRoast V2/tests/standalone-session.test.mjs"
```

## Standalone-Gerätesession

`src/device-session.js` bildet Pairing, gebundene Bearer-Authentifizierung, Control-Lease,
idempotente Control-Request-IDs, begrenzte Telemetrie-Nachlieferung und Rezeptlisten ab.
Das Trennen einer Netzwerksession sendet absichtlich **keinen** Stop- oder Ausgangsbefehl:
Eine autonome Röstung bleibt Eigentum des ESP32.

Die bestehende WebSerial-Oberfläche verwendet bis zur vollständigen UI-Umschaltung weiterhin
den Legacy-`RoastEngine`. Der neue Netzwerkpfad darf nicht durch dessen browserseitigen PID laufen.
Für eine öffentlich gehostete Website ist zusätzlich ein festgelegtes Browser-Trust-Modell nötig
(Same-Origin-Gerätehosting oder eng begrenztes CORS/PNA-Konzept); dieses Sicherheitsgate wird nicht
durch eine pauschale `Access-Control-Allow-Origin: *`-Freigabe umgangen.

## Sicherheit

Die Website ersetzt keine hardwareseitige Temperaturabschaltung, Netztrennung oder Beaufsichtigung. Bei Failsafe und Abkühlen wird Heizung `0` gesendet und das Lüfterziel auf `255` gesetzt. Der reale Lüfterausgang steigt auch im Failsafe ausschließlich über die Firmware-Rampe von höchstens 2 PWM-Schritten je 50 ms. Der Firmware-Failsafe bleibt verriegelt und lässt sich nur bei Heizung 0, Lüfter mindestens 50 und mindestens drei gesunden Messungen mit `reset failsafe` quittieren; der frühere dauerhaft unsichere Befehl `disable failsafe` existiert nicht mehr. Aus dem Cooling-Zustand ist weder Vorheizen noch direkter Röststart möglich; erst unter 60 °C wechselt die Steuerung zurück in den Leerlauf. Browser-/USB-Abbruch kann eine Hardware-Sicherheitsebene nicht ersetzen.
