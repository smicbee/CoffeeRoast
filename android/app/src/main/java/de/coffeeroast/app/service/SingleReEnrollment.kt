package de.coffeeroast.app.service

internal suspend fun <Credential> connectWithSingleReEnrollment(
    stored: Credential?,
    enroll: suspend () -> Credential,
    save: (Credential) -> Unit,
    remove: () -> Unit,
    connect: suspend (Credential) -> Unit,
    isAuthenticationFailure: (Throwable) -> Boolean,
    ensureCurrent: () -> Unit = {},
): Credential {
    val usedStored = stored != null
    ensureCurrent()
    var active = stored ?: enroll().also {
        ensureCurrent()
        save(it)
    }
    ensureCurrent()
    try {
        connect(active)
    } catch (error: Throwable) {
        if (!usedStored || !isAuthenticationFailure(error)) throw error
        ensureCurrent()
        remove()
        ensureCurrent()
        active = enroll()
        ensureCurrent()
        save(active)
        ensureCurrent()
        connect(active)
    }
    return active
}
