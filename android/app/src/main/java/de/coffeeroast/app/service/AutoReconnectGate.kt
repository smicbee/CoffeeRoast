package de.coffeeroast.app.service

import java.util.concurrent.atomic.AtomicBoolean

/** Process-scoped: a new process is the intended cold-start reset boundary. */
internal class AutoReconnectGate {
    private val suppressed = AtomicBoolean(false)
    fun suppress() { suppressed.set(true) }
    fun allowExplicitSearch() { suppressed.set(false) }
    fun isAllowed(): Boolean = !suppressed.get()
}
