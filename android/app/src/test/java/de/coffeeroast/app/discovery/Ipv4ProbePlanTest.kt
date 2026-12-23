package de.coffeeroast.app.discovery

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class Ipv4ProbePlanTest {

    @Test fun firstBootSetupLeaseProbesRoasterGatewayFirst() {
        val hosts = Ipv4ProbePlan.hosts(byteArrayOf(192.toByte(), 168.toByte(), 4, 2), 24)

        assertEquals("192.168.4.1", hosts.first())
        assertFalse("192.168.4.2" in hosts)
    }

    @Test fun scansOnlyUsablePeersInEnclosingSlash24() {
        val hosts = Ipv4ProbePlan.hosts(byteArrayOf(192.toByte(), 168.toByte(), 50, 113), 24)

        assertEquals(253, hosts.size)
        assertTrue("192.168.50.1" in hosts)
        assertTrue("192.168.50.254" in hosts)
        assertFalse("192.168.50.0" in hosts)
        assertFalse("192.168.50.113" in hosts)
        assertFalse("192.168.50.255" in hosts)
    }

    @Test fun scansThePhonesActualSlash24WhenThirdOctetIsZero() {
        val hosts = Ipv4ProbePlan.hosts(
            byteArrayOf(192.toByte(), 168.toByte(), 0, 73),
            24,
        )

        assertEquals(253, hosts.size)
        assertEquals("192.168.0.1", hosts.first())
        assertEquals("192.168.0.254", hosts.last())
        assertFalse("192.168.0.73" in hosts)
        assertTrue(hosts.all { it.startsWith("192.168.0.") })
        assertFalse("192.168.50.1" in hosts)
    }

    @Test fun respectsNarrowerSubnetBoundary() {
        val hosts = Ipv4ProbePlan.hosts(byteArrayOf(192.toByte(), 168.toByte(), 50, 130.toByte()), 25)

        assertEquals(125, hosts.size)
        assertTrue("192.168.50.129" in hosts)
        assertTrue("192.168.50.254" in hosts)
        assertFalse("192.168.50.127" in hosts)
        assertFalse("192.168.50.128" in hosts)
        assertFalse("192.168.50.130" in hosts)
        assertFalse("192.168.50.255" in hosts)
    }

    @Test fun broadNetworksAreBoundedToTheLocalSlash24() {
        val hosts = Ipv4ProbePlan.hosts(byteArrayOf(10, 23, 45, 67), 16)

        assertEquals(253, hosts.size)
        assertTrue(hosts.all { it.startsWith("10.23.45.") })
        assertFalse("10.23.45.67" in hosts)
    }

    @Test fun invalidOrPointToPointInputsDoNotScan() {
        assertTrue(Ipv4ProbePlan.hosts(byteArrayOf(192.toByte(), 168.toByte(), 50), 24).isEmpty())
        assertTrue(Ipv4ProbePlan.hosts(byteArrayOf(192.toByte(), 168.toByte(), 50, 1), 31).isEmpty())
        assertTrue(Ipv4ProbePlan.hosts(byteArrayOf(192.toByte(), 168.toByte(), 50, 1), 33).isEmpty())
    }
}
