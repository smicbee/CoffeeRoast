package de.coffeeroast.app.runtime

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class ConnectionGenerationGuardTest {
    @Test fun newConnectionInvalidatesOlderWorkButRefreshSnapshotDoesNot() {
        val guard = ConnectionGenerationGuard()
        val first = guard.next()
        assertTrue(guard.isCurrent(first))
        assertTrue(guard.isCurrent(guard.current()))

        val second = guard.next()
        assertFalse(guard.isCurrent(first))
        assertTrue(guard.isCurrent(second))
        assertTrue(guard.isCurrent(guard.current()))
    }
}
