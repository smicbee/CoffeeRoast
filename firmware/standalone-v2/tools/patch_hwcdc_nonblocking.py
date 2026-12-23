"""Fail-closed, idempotent patch for the pinned CoffeeRoast ESP32 3.3.10 core.
Only the zero-timeout path changes; other core users retain previous behavior.
"""
from pathlib import Path
import hashlib
import sys
ORIGINAL_SHA256 = 'c5ed5fdd05aa0df9b74d390812643599223f96b459256718d0ad328aeaba6a8a'
MARKER = '  // COFFEEROAST_ZERO_TIMEOUT_FIFO_V1'
LINK_GUARD = 'extern "C" void coffeeroast_hwcdc_nonblocking_v1() {}\n\n'
WRITE_SIGNATURE = 'size_t HWCDC::write(const uint8_t *buffer, size_t size) {'
ANCHOR = '  if (!isCDC_Connected()) {\n    // just pop/push RingBuffer and apply FIFO policy'
PATCH = r"""  // COFFEEROAST_ZERO_TIMEOUT_FIFO_V1
  // Never use the disconnected overwrite FIFO for nonblocking callers.
  // One try, truthful acceptance, and preserve previously queued bytes even
  // when the USB line-state changes between the caller's check and this call.
  if (tx_timeout_ms == 0) {
    const bool accepted = xRingbufferSend(tx_ring_buf, (void *)buffer, size, 0) == pdTRUE;
    hw_cdc_enable_tx_intr();
    xSemaphoreGive(tx_lock);
    return accepted ? size : 0;
  }
"""
def patched(text):
    if MARKER in text:
        original = text.replace(PATCH, '', 1).replace(LINK_GUARD, '', 1)
        assert text.count(PATCH) == 1, 'changed/incomplete existing patch'
        assert hashlib.sha256(original.encode()).hexdigest() == ORIGINAL_SHA256, 'unexpected patched core'
        return text
    assert hashlib.sha256(text.encode()).hexdigest() == ORIGINAL_SHA256, 'unexpected core; inspect rather than patch blindly'
    assert text.count(ANCHOR) == 1
    return text.replace(ANCHOR, PATCH + ANCHOR).replace(WRITE_SIGNATURE, LINK_GUARD + WRITE_SIGNATURE)
if __name__ == '__main__':
    path = Path(sys.argv[1])
    text = path.read_text()
    result = patched(text)
    if result != text:
        backup = path.with_suffix('.cpp.coffeeroast-pre-zero-timeout')
        if backup.exists():
            assert backup.read_text() == text, 'backup mismatch'
        else:
            backup.write_text(text)
        path.write_text(result)
    print('HWCDC_NONBLOCKING_SHA256', hashlib.sha256(path.read_bytes()).hexdigest())
