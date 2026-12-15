package com.github.nyabanban.fuji.emulator.components.cmos

import java.nio.BufferOverflowException
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.ReadOnlyBufferException
import kotlin.math.floor
import kotlin.test.assertContentEquals
import kotlin.test.assertEquals
import kotlin.test.assertFailsWith
import kotlin.test.assertNotSame
import org.junit.jupiter.api.Test

class ExposureBayerScalerTest {
    @Test
    fun scalesEveryInputCodeAroundBlackIntoHeapAndDirectSlices() {
        val scaler = ExposureBayerScaler()
        for (depth in listOf(8, 12, 16)) {
            val wide = depth > 8
            val samples = if (wide) 65536 else 256
            val src = ByteBuffer.allocate(samples * if (wide) 2 else 1).order(ByteOrder.LITTLE_ENDIAN)
            // Permute all input codes so adjacent pixels exercise different LUT regions.
            for (i in 0 until samples) {
                val sample = (i * 31337) and (samples - 1)
                if (wide) src.putShort(sample.toShort()) else src.put(sample.toByte())
            }
            val max = (1 shl depth) - 1
            for (ratio in listOf(0.0, 0.25, 0.8264, 1.0, 2.0, 256.0, 256.01)) {
                val black = max / 10
                val expect = ByteBuffer.allocate(src.capacity()).order(ByteOrder.LITTLE_ENDIAN)
                for (i in 0 until samples) {
                    val sample = (i * 31337) and (samples - 1)
                    val signal = sample - black
                    val scaled = if (ratio <= 256.0) {
                        val quantized = floor(ratio * 65536.0 + 0.5) / 65536.0
                        black + floor(signal * quantized + 0.5).toInt()
                    } else {
                        (black + signal * ratio + 0.5).toInt()
                    }.coerceIn(0, max)
                    if (wide) expect.putShort(scaled.toShort()) else expect.put(scaled.toByte())
                }
                for (direct in listOf(false, true)) {
                    val size = src.capacity() + 7
                    val root = if (direct) ByteBuffer.allocateDirect(size) else ByteBuffer.allocate(size)
                    root.put(2, 0x35)
                    root.put(size - 4, 0x65)
                    val slice = root.position(1).slice()
                    slice.position(2).limit(src.capacity() + 2)
                    val order = slice.order()
                    scaler.copy(src.array(), slice, ratio, black, depth)
                    assertEquals(slice.limit(), slice.position())
                    assertEquals(order, slice.order())
                    val actual = ByteArray(src.capacity())
                    root.get(3, actual)
                    assertContentEquals(expect.array(), actual)
                    assertEquals(0x35.toByte(), root.get(2))
                    assertEquals(0x65.toByte(), root.get(size - 4))
                }
            }
        }
    }

    @Test
    fun rejectsIncompleteOrReadOnlyDestinationsWithoutAdvancingThem() {
        val scaler = ExposureBayerScaler()
        val src = ByteArray(16)
        val small = ByteBuffer.allocate(15)
        val readOnly = ByteBuffer.allocate(16).asReadOnlyBuffer()
        assertFailsWith<BufferOverflowException> { scaler.copy(src, small, 2.0, 0, 16) }
        assertFailsWith<ReadOnlyBufferException> { scaler.copy(src, readOnly, 2.0, 0, 16) }
        assertEquals(0, small.position())
        assertEquals(0, readOnly.position())
    }

    @Test
    fun ongoingOwnerReadSurvivesMultipleWorkerPublications() {
        val buffers = PublishedBayerBuffers(4)
        for (ownerFrame in 0..4) {
            val read = buffers.pinForOwner()
            val expected = read.copyOf()
            repeat(3) {
                assertNotSame(read, buffers.back)
                buffers.back.fill((ownerFrame * 3 + it + 1).toByte())
                buffers.publishBack()
                assertContentEquals(expected, read)
            }
        }
    }

    @Test
    fun sourceGenerationCacheMatchesDirectScalingAndInvalidatesOnChange() {
        val scaler = ExposureBayerScaler()
        val srcA = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
            .putShort(100).putShort(500).putShort(1000).putShort(2000).array()
        val srcB = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
            .putShort(200).putShort(600).putShort(1200).putShort(3000).array()
        val direct = ByteBuffer.allocate(8)
        scaler.copy(srcA, direct, 1.5, 64, 14)

        val cached1 = ByteBuffer.allocate(8)
        scaler.copy(srcA, cached1, 1.5, 64, 14, sourceGeneration = 7L)
        val cached2 = ByteBuffer.allocateDirect(8)
        scaler.copy(srcA, cached2, 1.5, 64, 14, sourceGeneration = 7L)
        val cached2Bytes = ByteArray(8)
        cached2.flip().get(cached2Bytes)
        assertContentEquals(direct.array(), cached1.array())
        assertContentEquals(direct.array(), cached2Bytes)

        val directB = ByteBuffer.allocate(8)
        scaler.copy(srcB, directB, 1.5, 64, 14)
        val cachedB = ByteBuffer.allocate(8)
        scaler.copy(srcB, cachedB, 1.5, 64, 14, sourceGeneration = 8L)
        assertContentEquals(directB.array(), cachedB.array())
    }

    @Test
    fun nativeSimdEvScalerMatchesJvmBitForBitAndBenchmarks1024x576() {
        val pixels = 1024 * 576
        val src = ByteArray(pixels * 2)
        for (i in 0 until pixels) {
            val s = (i * 197 + 13) and 0x3FFF
            src[i * 2] = (s and 0xFF).toByte()
            src[i * 2 + 1] = ((s ushr 8) and 0xFF).toByte()
        }
        val jvmScaler = ExposureBayerScaler()
        val nativeScaler = ExposureBayerScaler()
        val jvmDst = ByteBuffer.allocate(src.size)
        val nativeDst = ByteBuffer.allocate(src.size)
        val ratios = doubleArrayOf(0.5, 0.71, 0.84, 1.19, 1.41, 2.0, 2.83, 4.0)

        // Verify bit-exact parity across all EV ratios
        for (r in ratios) {
            jvmDst.clear()
            nativeDst.clear()
            NativeBayerScalerBridge.forceDisabled = true
            try {
                jvmScaler.copy(src, jvmDst, r, 512, 14)
            } finally {
                NativeBayerScalerBridge.forceDisabled = false
            }
            nativeScaler.copy(src, nativeDst, r, 512, 14)
            assertContentEquals(jvmDst.array(), nativeDst.array(), "EV ratio=$r mismatch")
        }

        // Benchmark EV sweep (varying ratio each frame, simulating real AF/AE convergence)
        val iters = 40
        NativeBayerScalerBridge.forceDisabled = true
        val jvmMs = try {
            repeat(5) { idx -> jvmDst.clear(); jvmScaler.copy(src, jvmDst, ratios[idx % ratios.size], 512, 14) }
            val t0 = System.nanoTime()
            repeat(iters) { idx -> jvmDst.clear(); jvmScaler.copy(src, jvmDst, ratios[idx % ratios.size], 512, 14) }
            (System.nanoTime() - t0) / 1e6 / iters
        } finally {
            NativeBayerScalerBridge.forceDisabled = false
        }
        val nativeMs = if (NativeBayerScalerBridge.isAvailable) {
            repeat(5) { idx -> nativeDst.clear(); nativeScaler.copy(src, nativeDst, ratios[idx % ratios.size], 512, 14) }
            val t0 = System.nanoTime()
            repeat(iters) { idx -> nativeDst.clear(); nativeScaler.copy(src, nativeDst, ratios[idx % ratios.size], 512, 14) }
            (System.nanoTime() - t0) / 1e6 / iters
        } else {
            jvmMs
        }
        println(
            "[BENCH-A2-EV-SCALER 1024x576] nativeAvailable=${NativeBayerScalerBridge.isAvailable} " +
                "JVM_LUT=${"%.3f".format(jvmMs)} ms -> Native_SIMD=${"%.3f".format(nativeMs)} ms " +
                "(${"%.2f".format(jvmMs / nativeMs.coerceAtLeast(1e-6))}x)"
        )
    }
}
