package de.coffeeroast.app.discovery

import org.junit.Assert.*
import org.junit.Test

class AutoConnectClaimTest {
    @Test fun firstValidatedCandidateWinsAndLateCallbacksCannotReplaceIt() {
        val claim = AutoConnectClaim()
        assertTrue(claim.shouldValidate("http://192.168.50.10/"))
        assertTrue(claim.claim("http://192.168.50.10/"))
        assertEquals("http://192.168.50.10/", claim.winner())
        assertFalse(claim.shouldValidate("http://192.168.50.11/"))
        assertFalse(claim.claim("http://192.168.50.11/"))
        assertEquals("http://192.168.50.10/", claim.winner())
    }

    @Test fun duplicateCandidateIsValidatedOnlyOnceBeforeAClaim() {
        val claim = AutoConnectClaim()
        assertTrue(claim.shouldValidate("http://192.168.50.10/"))
        assertFalse(claim.shouldValidate("http://192.168.50.10/"))
        assertNull(claim.winner())
        assertTrue(claim.shouldValidate("http://192.168.50.11/"))
        assertTrue(claim.claim("http://192.168.50.11/"))
    }

    @Test fun unvalidatedCandidateCannotBeClaimed() {
        val claim = AutoConnectClaim()
        assertFalse(claim.claim("http://192.168.50.99/"))
        assertNull(claim.winner())
    }
}
