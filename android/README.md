# CoffeeRoast Android

Hybride Kotlin-/Compose-App für den lokalen Standalone-Röster: Discovery, Zero-Touch,
Credential-Schutz, Foreground Service und Live-Status sind nativ. Die vom Röster selbst
ausgelieferte, versionstreue Volloberfläche läuft als streng auf den validierten lokalen
Gerätehost begrenzte Controller-Ansicht in einer gehärteten WebView.

## Funktionen

- mDNS-Discovery über `_coffeeroast._tcp.local`
- automatische Auswahl des ersten über `/api/v1/device` validierten kompatiblen Rösters
- Zero-Touch-Erstregistrierung über `/api/v1/auth/enroll`, ohne Pairing-Code oder Benutzerinteraktion
- persistente App-Client-ID und Bearer-Token pro stabiler Rösteridentität
- einmaliges automatisches Re-Enrollment bei abgelehntem gespeicherten Token
- Tokenverschlüsselung per AES-256-GCM mit nicht exportierbarem Android-Keystore-Key
- Live-Telemetrie über WebSocket mit begrenztem REST-Catch-up
- persistente Roastlog-Summaries, maximal 20 Läufe
- Dashboard für Temperatur, Zielwert, Heater, Lüfter, State und Fault
- leasegebundene Start/Pause/Resume-/Failsafe-Aktionen; STOP bleibt leasefreie Safety-Aktion
- Foreground Service mit Zwei-Sekunden-Polling als WebSocket-Fallback
- Service-/UI-Disconnect verändert niemals Controlleroutputs und stoppt keinen autonomen Roast
- standardmäßiger Controller-Tab mit derselben Geräteoberfläche wie im Browser, einschließlich
  Prozessgraph, Rezeptkatalog/-editor, Aktivierung, Auto-Stop, Roastlog-Viewer und Systemansicht
- separater nativer Live-Status-Tab als ausfallsicherer kompakter Überblick

## Safety- und Datenschutzgrenzen

- Nur Loopback, RFC1918, IPv4-Link-local, IPv6-ULA/Link-local sowie lokale Namen werden akzeptiert; DNS-Ergebnisse werden erneut auf lokale Adressen geprüft.
- Credentials in URLs, öffentliche Hosts und HTTP-Redirects werden abgewiesen.
- Zugangstoken liegen nicht im Klartext in SharedPreferences, Logs oder Intents.
- Der Foreground Service erhält nur Geräteadresse und Aktionsnamen; Credentials lädt er intern aus dem Keystore-Store.
- MQTT-Remote-Start ist kein Bestandteil der App oder Firmware-Integration.
- Die Firmware bleibt letzte Autorität für Lease, Zustandsmaschine und Safety-Interlocks.
- Die Controller-WebView akzeptiert ausschließlich `http` zum bereits validierten Gerätehost
  auf dessen Control- oder Live-Port. Fremde Hosts, zusätzliche Ports, HTTPS-Redirects,
  `file:`, `content:` und `intent:` werden blockiert; es existiert kein JavaScript-Bridge-Objekt.
- Der aktuelle Gerätevertrag bietet nur HTTP/WebSocket ohne TLS. Keystore-Schutz schützt gespeicherte Tokens, nicht deren Transport gegen Mitschneiden oder MITM im LAN. Produktiv deshalb nur in einem vertrauenswürdigen/isolierten lokalen Netz verwenden, bis Firmware-TLS vorhanden ist.

## Reproduzierbarer Build

Voraussetzungen:

- JDK 17 mit `javac`
- Android SDK Platform 36
- Android Build Tools 36.0.0

```bash
./build.sh
```

Der Gradle Wrapper ist auf Gradle 9.5.0 gepinnt; AGP 9.3.0 verwendet eingebautes Kotlin. Compose Compiler 2.3.21 und Compose BOM 2026.06.00 sind explizit gepinnt.

Debug-APK:

```text
app/build/outputs/apk/debug/app-debug.apk
```

## Geräteabnahme

Version 0.2.0 wurde per Wireless ADB auf einem Xiaomi 14 Ultra installiert und kalt gestartet.
Paketversion, Prozessstart und laufende MainActivity wurden bestätigt. Die visuelle Controller-,
Rezept-, Log- und Systemprüfung benötigt ein entsperrtes Gerät; bei der letzten Abnahme war der
Keyguard aktiv und `mInputRestricted=true`. Keystore-Roundtrip über einen Prozess-/Geräteneustart
und reale Control-Aktionen bleiben separate HIL-Gates.
