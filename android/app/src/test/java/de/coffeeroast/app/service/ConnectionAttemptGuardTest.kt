package de.coffeeroast.app.service

import kotlinx.coroutines.CancellationException
import org.junit.Assert.fail
import org.junit.Test

class ConnectionAttemptGuardTest {
    @Test fun newerSearchInvalidatesOlderProbeOrEnrollmentWork() {
        val guard = ConnectionAttemptGuard()
        val first = guard.begin()
        guard.requireCurrent(first)
        val second = guard.begin()
        assertStale { guard.requireCurrent(first) }
        guard.requireCurrent(second)
    }

    @Test fun manualDisconnectInvalidatesCurrentAttempt() {
        val guard = ConnectionAttemptGuard()
        val active = guard.begin()
        guard.invalidate()
        assertStale { guard.requireCurrent(active) }
    }

    private fun assertStale(block: () -> Unit) {
        try {
            block()
            fail("stale attempt must be cancelled")
        } catch (_: CancellationException) {
            // expected
        }
    }
}
