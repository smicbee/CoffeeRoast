package de.coffeeroast.app.discovery

object Ipv4ProbePlan {
    private const val MAX_PREFIX_SPAN = 24

    fun hosts(address: ByteArray, prefixLength: Int): List<String> {
        if (address.size != 4 || prefixLength !in 0..30) return emptyList()
        val effectivePrefix = maxOf(prefixLength, MAX_PREFIX_SPAN)
        val value = address.fold(0L) { result, octet ->
            (result shl 8) or (octet.toLong() and 0xFF)
        }
        val hostBits = 32 - effectivePrefix
        val mask = (0xFFFF_FFFFL shl hostBits) and 0xFFFF_FFFFL
        val network = value and mask
        val broadcast = network or (mask.inv() and 0xFFFF_FFFFL)
        if (broadcast - network <= 1) return emptyList()

        return (network + 1 until broadcast)
            .asSequence()
            .filter { it != value }
            .map(::format)
            .toList()
    }


    private fun format(value: Long): String = listOf(
        value ushr 24,
        value ushr 16,
        value ushr 8,
        value,
    ).joinToString(".") { (it and 0xFF).toString() }
}
