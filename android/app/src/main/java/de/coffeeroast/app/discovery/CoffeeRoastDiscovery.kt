package de.coffeeroast.app.discovery

import android.content.Context
import android.net.ConnectivityManager
import android.net.LinkAddress
import android.net.Network
import android.net.NetworkCapabilities
import android.net.nsd.NsdManager
import android.net.nsd.NsdServiceInfo
import android.net.wifi.WifiManager
import java.net.Inet4Address

import java.net.InetSocketAddress
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.channels.awaitClose
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.callbackFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Semaphore
import kotlinx.coroutines.sync.withPermit

data class DiscoveryCandidate(
    val serviceName: String,
    val host: String,
    val port: Int,
    val network: Network? = null,
) {
    val baseUrl: String get() = "http://$host:$port/"
    val validationKey: String get() = "${network?.networkHandle ?: "default"}:$baseUrl"
}

class CoffeeRoastDiscovery(context: Context) {
    private val nsd = context.getSystemService(NsdManager::class.java)
    private val wifi = context.applicationContext.getSystemService(WifiManager::class.java)
    private val connectivity = context.getSystemService(ConnectivityManager::class.java)

    fun devices(): Flow<DiscoveryCandidate> = callbackFlow {
        val multicastLock = wifi.createMulticastLock("coffeeroast-nsd").apply {
            setReferenceCounted(false)
            acquire()
        }
        val nsdStarted = AtomicBoolean(false)
        val discovery = object : NsdManager.DiscoveryListener {
            override fun onDiscoveryStarted(type: String) = Unit
            override fun onDiscoveryStopped(type: String) = Unit
            override fun onStartDiscoveryFailed(type: String, code: Int) {
                if (nsdStarted.getAndSet(false)) runCatching { nsd.stopServiceDiscovery(this) }
            }
            override fun onStopDiscoveryFailed(type: String, code: Int) = Unit
            override fun onServiceLost(service: NsdServiceInfo) = Unit
            override fun onServiceFound(service: NsdServiceInfo) {
                if (service.serviceType != SERVICE_TYPE) return
                nsd.resolveService(service, object : NsdManager.ResolveListener {
                    override fun onResolveFailed(info: NsdServiceInfo, code: Int) = Unit
                    override fun onServiceResolved(info: NsdServiceInfo) {
                        val host = info.host?.hostAddress ?: return
                        trySend(DiscoveryCandidate(
                            info.serviceName,
                            if (host.contains(':')) "[$host]" else host,
                            info.port,
                        ))
                    }
                })
            }
        }
        nsdStarted.set(true)
        runCatching {
            nsd.discoverServices(SERVICE_TYPE, NsdManager.PROTOCOL_DNS_SD, discovery)
        }.onFailure {
            nsdStarted.set(false)
        }

        val probeJob = launch(Dispatchers.IO) {
            delay(HTTP_PROBE_DELAY_MS)
            probeLocalHttpServers().forEach { send(it) }
        }
        awaitClose {
            probeJob.cancel()
            if (nsdStarted.getAndSet(false)) runCatching { nsd.stopServiceDiscovery(discovery) }
            if (multicastLock.isHeld) multicastLock.release()
        }
    }


    private suspend fun probeLocalHttpServers(): List<DiscoveryCandidate> = coroutineScope {
        val permits = Semaphore(MAX_PARALLEL_HTTP_PROBES)
        localLans().flatMap { (network, linkAddress) ->
            Ipv4ProbePlan.hosts(linkAddress.address.address, linkAddress.prefixLength).map { host ->
                async(Dispatchers.IO) {
                    permits.withPermit {
                        if (hasHttpServer(network, host)) {
                            DiscoveryCandidate("CoffeeRoast HTTP probe", host, HTTP_PORT, network)
                        } else {
                            null
                        }
                    }
                }
            }
        }.awaitAll().filterNotNull()
    }

    private fun localLans(): List<Pair<Network, LinkAddress>> = connectivity.allNetworks
        .mapNotNull { network ->
            val capabilities = connectivity.getNetworkCapabilities(network) ?: return@mapNotNull null
            if (!capabilities.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) &&
                !capabilities.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)) return@mapNotNull null
            val linkAddress = connectivity.getLinkProperties(network)?.linkAddresses
                ?.firstOrNull { it.address is Inet4Address && it.address.isSiteLocalAddress }
                ?: return@mapNotNull null
            network to linkAddress
        }
        .distinctBy { (network, linkAddress) -> "${network.networkHandle}:${linkAddress.address.hostAddress}/${linkAddress.prefixLength}" }

    private fun hasHttpServer(network: Network, host: String): Boolean = runCatching {
        network.socketFactory.createSocket().use { socket ->
            socket.connect(InetSocketAddress(host, HTTP_PORT), HTTP_PROBE_TIMEOUT_MS)
        }
        true
    }.getOrDefault(false)

    companion object {
        const val SERVICE_TYPE = "_coffeeroast._tcp."
        private const val HTTP_PORT = 80
        private const val HTTP_PROBE_DELAY_MS = 500L
        private const val HTTP_PROBE_TIMEOUT_MS = 350
        private const val MAX_PARALLEL_HTTP_PROBES = 24
    }
}
