package com.github.nyabanban.fuji.emulator.runtime

import com.github.nyabanban.fuji.emulator.api.MmioDevice
import com.github.nyabanban.fuji.emulator.api.TickAwareMmioDevice
import org.junit.jupiter.api.Test
import java.util.concurrent.RejectedExecutionException
import java.util.concurrent.atomic.AtomicInteger
import kotlin.test.*

class OwnerLoopAndRouterTurboTest {
    @Test
    fun ownerLoopAdaptiveSpinHandlesRapidSlicesExternalSubmitsAndCleanShutdown() {
        val owner = OwnerLoop(capacity = 64)
        try {
            val externalWakeCount = AtomicInteger(0)
            owner.onExternalSubmit = { externalWakeCount.incrementAndGet() }

            var sum = 0
            for (i in 1..200) {
                sum += owner.submitRunnerSlice {
                    owner.requireOwner()
                    i
                }.join()
            }
            assertEquals(20_100, sum)
            assertEquals(0, externalWakeCount.get(), "submitRunnerSlice must not trigger onExternalSubmit")

            val ext = owner.submit {
                owner.requireOwner()
                42
            }.join()
            assertEquals(42, ext)
            assertEquals(1, externalWakeCount.get())
        } finally {
            owner.close()
        }
        assertFalse(owner.isRunning)
        val rejected = owner.submit { 1 }
        assertTrue(rejected.isCompletedExceptionally)
        assertFailsWith<java.util.concurrent.CompletionException> { rejected.join() }
            .also { assertIs<RejectedExecutionException>(it.cause) }
    }

    @Test
    fun mmioRouterPrimitiveAwareLookupTracksDirtyAndExcludedDevices() {
        var nextA = 100L
        var nextB = 50L
        var ticksA = 0
        var ticksB = 0
        val devA = object : TickAwareMmioDevice {
            override val clockOrder = 10
            override fun nextDeadline(): Long? = if (nextA == Long.MAX_VALUE) null else nextA
            override fun nextInterestedTick(): Long = nextA
            override fun beforeInstruction(tick: Long) { ticksA++; nextA = Long.MAX_VALUE }
            override fun read(offset: Long, size: Int): Long = 0x1111_2222L
            override fun write(offset: Long, size: Int, value: Long) {}
        }
        val devB = object : TickAwareMmioDevice {
            override val clockOrder = 20
            override fun nextDeadline(): Long? = if (nextB == Long.MAX_VALUE) null else nextB
            override fun nextInterestedTick(): Long = nextB
            override fun beforeInstruction(tick: Long) { ticksB++; nextB = Long.MAX_VALUE }
            override fun read(offset: Long, size: Int): Long = 0x3333_4444L
            override fun write(offset: Long, size: Int, value: Long) {}
        }
        val router = MmioRouter(
            listOf(
                MmioWindow("soc-timer", 0xFFF3_C300L, 0x50L, devB),
                MmioWindow("soc-adc", 0xFFF4_0000L, 0x100L, devA),
            ),
        )
        assertEquals(50L, router.refreshNextScheduledTick())
        assertEquals(100L, router.nextScheduledTickExcluding(devB))
        assertEquals(50L, router.nextScheduledTickExcluding(devA))

        // Alternating accesses hit 2-slot MRU cache cleanly
        assertEquals(0x1111_2222L, router.read(0xFFF4_0000L, 4))
        assertEquals(0x3333_4444L, router.read(0xFFF3_C300L, 4))
        assertEquals(0x1111_2222L, router.read(0xFFF4_0000L, 4))

        // markDeviceDirty refreshes updated schedule via zero-boxing lookup table
        nextA = 25L
        router.markDeviceDirty(devA)
        assertEquals(25L, router.refreshNextScheduledTick())
        router.beforeInstructionExcluding(30L, devB)
        assertEquals(1, ticksA)
        assertEquals(0, ticksB)
        assertEquals(50L, router.refreshNextScheduledTick())
    }
}
