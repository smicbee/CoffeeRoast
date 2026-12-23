package de.coffeeroast.app.service

import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class AutoReconnectGateTest {
    @Test fun explicitDisconnectBlocksStickyRestartUntilExplicitSearch() {
        val gate = AutoReconnectGate()
        assertTrue(gate.isAllowed())
        gate.suppress()
        assertFalse(gate.isAllowed())
        gate.allowExplicitSearch()
        assertTrue(gate.isAllowed())
    }
}
