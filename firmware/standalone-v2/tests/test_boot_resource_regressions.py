#!/usr/bin/env python3
"""Static regressions for the ESP32-S3 first-boot resource/TLS fixes."""
from pathlib import Path
import re

SKETCH = Path(__file__).parents[1] / "examples/CoffeeRoastStandalone/CoffeeRoastStandalone.ino"
source = SKETCH.read_text()

# The AP starts after setup has created all runtime queues. Queue item storage
# must therefore use PSRAM on the N8R8 target; the internal-heap fallback is
# retained only for non-PSRAM builds and is not used by the target profile.
assert "xQueueCreateWithCaps(length, itemSize, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)" in source
setup = source[source.index("void setup() {"):source.index("void loop() {")]
assert "createRuntimeQueue(" in setup
assert not re.search(r"\bxQueueCreate\s*\(", setup)
assert re.search(r'kFirmwareVersion\[\] = "2\.0\.0-core\d+"', source)
assert "count > SIZE_MAX / size" in source
assert "mbedtls_platform_set_calloc_free(cryptoCalloc, heap_caps_free)" in setup
assert setup.index("mbedtls_platform_set_calloc_free") < setup.index("xTaskCreatePinnedToCore")
assert "xTaskCreatePinnedToCore(recoveryNetworkTaskEntry" in setup

# Extract the exact embedded PEM and parse it with cryptography. This catches
# one-character/base64 corruption that openssl would otherwise only reveal at
# runtime when the reset-report task first connects.
from cryptography import x509
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.backends import default_backend
match = re.search(
    r'kResetReportRootCa\[\] PROGMEM = R"PEM\(\n(.*?)\n\)PEM";',
    source,
    re.S,
)
assert match is not None
pem = match.group(1).encode()
cert = x509.load_pem_x509_certificate(pem, default_backend())
assert cert.subject.rfc4514_string().endswith("CN=ISRG Root X1,O=Internet Security Research Group,C=US")
assert cert.fingerprint(hashes.SHA256()).hex() == (
    "96bcec06264976f37460779acf28c5a7cfe8a3c0aae11a8ffcee05c0bddf08c6"
)
print("boot resource and embedded ISRG Root X1 regressions: PASS")
