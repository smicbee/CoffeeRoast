package de.coffeeroast.app.service

import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.CancellationException
import org.junit.Assert.assertEquals
import org.junit.Assert.fail
import org.junit.Test

class SingleReEnrollmentTest {
    private class AuthFailure : RuntimeException()

    @Test fun storedCredentialGetsExactlyOneEnrollmentAndOneRetry() = runBlocking {
        var enrollments = 0
        var removals = 0
        var saves = 0
        var attempts = 0
        val active = connectWithSingleReEnrollment(
            stored = "stale",
            enroll = { enrollments += 1; "fresh" },
            save = { saves += 1 },
            remove = { removals += 1 },
            connect = { credential -> attempts += 1; if (credential == "stale") throw AuthFailure() },
            isAuthenticationFailure = { it is AuthFailure },
        )
        assertEquals("fresh", active)
        assertEquals(1, enrollments)
        assertEquals(1, removals)
        assertEquals(1, saves)
        assertEquals(2, attempts)
    }

    @Test fun secondAuthenticationFailureDoesNotEnrollAgain() = runBlocking {
        var enrollments = 0
        var attempts = 0
        try {
            connectWithSingleReEnrollment(
                stored = "stale",
                enroll = { enrollments += 1; "still-rejected" },
                save = {},
                remove = {},
                connect = { attempts += 1; throw AuthFailure() },
                isAuthenticationFailure = { it is AuthFailure },
            )
            fail("second failure must escape")
        } catch (_: AuthFailure) {
            assertEquals(1, enrollments)
            assertEquals(2, attempts)
        }
    }

    @Test fun newlyEnrolledCredentialIsNotRecursivelyReEnrolled() = runBlocking {
        var enrollments = 0
        try {
            connectWithSingleReEnrollment(
                stored = null,
                enroll = { enrollments += 1; "new" },
                save = {},
                remove = {},
                connect = { throw AuthFailure() },
                isAuthenticationFailure = { it is AuthFailure },
            )
            fail("newly enrolled rejection must escape")
        } catch (_: AuthFailure) {
            assertEquals(1, enrollments)
        }
    }

    @Test fun invalidatedAttemptDoesNotRemoveOrReEnrollAfterAuthFailure() = runBlocking {
        var current = true
        var removals = 0
        var enrollments = 0
        try {
            connectWithSingleReEnrollment(
                stored = "stale",
                enroll = { enrollments += 1; "fresh" },
                save = {},
                remove = { removals += 1 },
                connect = { current = false; throw AuthFailure() },
                isAuthenticationFailure = { it is AuthFailure },
                ensureCurrent = { if (!current) throw CancellationException("stale") },
            )
            fail("stale attempt must be cancelled")
        } catch (_: CancellationException) {
            assertEquals(0, removals)
            assertEquals(0, enrollments)
        }
    }
}
