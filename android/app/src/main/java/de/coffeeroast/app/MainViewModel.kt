package de.coffeeroast.app

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import de.coffeeroast.app.model.ControlAction
import de.coffeeroast.app.runtime.ConnectionRuntime
import de.coffeeroast.app.service.RoastConnectionService
import kotlinx.coroutines.flow.SharingStarted
import kotlinx.coroutines.flow.stateIn

class MainViewModel(application: Application) : AndroidViewModel(application) {
    val connection = ConnectionRuntime.state.stateIn(
        viewModelScope,
        SharingStarted.WhileSubscribed(5_000),
        ConnectionRuntime.state.value,
    )

    init { RoastConnectionService.autostart(application) }

    fun search() = RoastConnectionService.discover(getApplication())
    fun control(action: ControlAction) = RoastConnectionService.control(getApplication(), action)
}
