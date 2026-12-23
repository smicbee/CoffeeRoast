package de.coffeeroast.app.service

import kotlinx.coroutines.CancellationException
import java.util.concurrent.atomic.AtomicLong

internal class ConnectionAttemptGuard {
    private val generation = AtomicLong(0L)
    fun begin(): Long = generation.incrementAndGet()
    fun invalidate() { generation.incrementAndGet() }
    fun requireCurrent(candidate: Long) {
        if (generation.get() != candidate) throw CancellationException("stale connection attempt")
    }
}
